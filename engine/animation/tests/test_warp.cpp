// Motion warping (manual chapter 32, "Motion warping"): a vault and a mantle land on targets at any height.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/animation/animator.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/modifiers.hpp"
#include "jage/animation/system.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace sc = jage::scene;
namespace j = jage::core::json;

namespace {

constexpr float kPi = 3.14159265f;
constexpr float kHeights[] = {0.75f, 1.25f, 1.75f, 2.25f, 2.5f};
constexpr std::uint64_t kAvatar = 0x7c01, kMantle = 0x7c10, kVault = 0x7c11, kRun = 0x7c12, kMantleGraph = 0x7c20, kVaultGraph = 0x7c21, kRunGraph = 0x7c22;

an::Quat yaw(float radians) { return an::qaxis_angle({0, 1, 0}, radians); }
float degrees(float radians) { return radians * 180.0f / kPi; }

// bit for bit, member by member: the struct has padding, which holds anything
bool same_target(const an::WarpTarget& a, const an::WarpTarget& b) {
    const auto same = [](const auto& x, const auto& y) { return std::memcmp(&x, &y, sizeof(x)) == 0; };
    return a.name == b.name && a.active == b.active && a.result == b.result && a.axis == b.axis && a.clip == b.clip && a.window == b.window && same(a.position, b.position) &&
           same(a.rotation, b.rotation) && same(a.asked, b.asked) && same(a.start, b.start) && same(a.reached, b.reached) && same(a.scale, b.scale) && same(a.offset, b.offset) &&
           same(a.turn, b.turn);
}

// a biped facing +z, its left at +x: the hips 0.9 m up, the shoulders at 1.4 m, the arms hanging
an::Skeleton biped() {
    an::Skeleton s;
    s.names = {"root", "Hips", "Spine", "Chest", "Head", "LeftUpperArm", "LeftLowerArm", "LeftHand", "RightUpperArm", "RightLowerArm", "RightHand",
               "LeftUpperLeg", "LeftLowerLeg", "LeftFoot", "RightUpperLeg", "RightLowerLeg", "RightFoot"};
    s.parents = {-1, 0, 1, 2, 3, 3, 5, 6, 3, 8, 9, 1, 11, 12, 1, 14, 15};
    auto at = [](float x, float y, float z) { return an::Bone{{x, y, z}, {}, {1, 1, 1}}; };
    s.rest = {at(0, 0, 0), at(0, 0.9f, 0), at(0, 0.15f, 0), at(0, 0.2f, 0), at(0, 0.3f, 0), at(0.18f, 0.15f, 0), at(0, -0.28f, 0.02f), at(0, -0.27f, -0.02f),
              at(-0.18f, 0.15f, 0), at(0, -0.28f, 0.02f), at(0, -0.27f, -0.02f), at(0.1f, 0, 0), at(0, -0.42f, 0.02f), at(0, -0.4f, -0.02f),
              at(-0.1f, 0, 0), at(0, -0.42f, 0.02f), at(0, -0.4f, -0.02f)};
    return s;
}

bool load_source(const char* file, an::ClipSource& src, std::string& error) {
    std::string text;
    if (!jage::platform::read_text(std::string(JAGE_ANIMATION_FIXTURES) + "/warp/" + file, text)) { error = std::string("cannot read ") + file; return false; }
    j::Value v;
    j::ParseError pe;
    if (!j::parse(text, v, pe)) { error = std::string(file) + " is no JSON"; return false; }
    return an::clip_from_json(v, src, error);
}

an::Clip fixture_clip(const char* file, const an::Skeleton& rig) {
    an::ClipSource src;
    std::string error;
    if (!load_source(file, src, error)) std::printf("    %s\n", error.c_str());
    return an::compress(src, an::Compression{}, &rig);
}

struct StateClip { std::uint64_t clip; const char* name; };
// a graph of one state per clip, the first the default
an::Graph states(std::initializer_list<StateClip> list) {
    an::Graph g;
    g.name = list.begin()->name;
    an::Layer l;
    l.name = "Base Layer";
    an::Machine m;
    m.name = l.name;
    m.path = l.name;
    for (const StateClip& sc : list) {
        char id[17];
        std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(sc.clip));
        g.motions.push_back(an::Motion{sc.name, id, an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
        an::State s;
        s.name = sc.name;
        s.path = std::string("Base Layer.") + sc.name;
        s.motion = static_cast<int>(g.motions.size() - 1);
        m.states.push_back(static_cast<int>(l.states.size()));
        l.states.push_back(s);
    }
    m.default_state = 0;
    l.machines.push_back(m);
    g.layers.push_back(l);
    an::Graph resolved;
    std::vector<std::string> issues;
    (void)an::graph_from_json(an::graph_to_json(g), resolved, issues);
    return resolved;
}

// a looping run: the root 3 m a second forward
an::Clip run_clip(const an::Skeleton& rig) {
    an::ClipSource src;
    src.name = "Run";
    src.duration = 1;
    src.sample_rate = 30;
    src.root_bone = "root";
    src.settings.loop = true;
    an::BoneCurves root;
    root.bone = "root";
    root.has_t = true;
    for (int k = 0; k <= 30; ++k) {
        const float t = static_cast<float>(k) / 30.0f;
        root.t[0].keys.push_back(an::CurveKey{t, 0, 0, 0, false});
        root.t[1].keys.push_back(an::CurveKey{t, 0, 0, 0, false});
        root.t[2].keys.push_back(an::CurveKey{t, 3 * t, 3, 3, false});
    }
    src.bones.push_back(root);
    return an::compress(src, an::Compression{}, &rig);
}

// the assets every climber plays: the biped, the fixture clips with their warp windows, a graph of one state each
void register_assets() {
    an::reset_system();
    an::link_animation_components();
    const an::Skeleton rig = biped();
    an::Avatar avatar;
    avatar.name = "biped";
    avatar.skeleton = rig;
    an::register_avatar(kAvatar, avatar);
    an::register_clip(kMantle, fixture_clip("mantle.clip.json", rig));
    an::register_clip(kVault, fixture_clip("vault.clip.json", rig));
    an::register_clip(kRun, run_clip(rig));
    an::register_graph(kMantleGraph, states({{kMantle, "Mantle"}}));
    an::register_graph(kVaultGraph, states({{kVault, "Vault"}}));
    an::register_graph(kRunGraph, states({{kRun, "Run"}, {kMantle, "Mantle"}}));
}

// A character playing one clip with root motion. With `expose` a capsule is the mover: the test moves it by RootMotion as a
// game's controller does, and the animator's entity stays where it is.
struct Climber {
    ecs::World world;
    ecs::Entity entity, capsule;
    bool expose = false;
    std::string clip_name;
    explicit Climber(std::uint64_t graph, bool expose_mode, float start_yaw, bool warp = true) : expose(expose_mode) {
        clip_name = graph == kVaultGraph ? "Vault" : "Mantle";
        entity = world.create<an::Animator, sc::Transform, sc::LocalToWorld>();
        an::Animator* a = world.get<an::Animator>(entity);
        a->graph.id = graph;
        a->avatar.id = kAvatar;
        a->apply_root_motion = true;
        if (expose) {
            a->root_motion_mode = an::RootMotionMode::Expose;
            capsule = world.create<sc::Transform>();
        }
        mover().rotation = yaw(start_yaw);
        if (!warp) return;
        (void)world.add(entity, ecs::type_id<an::MotionWarp>());
        if (expose) world.get<an::MotionWarp>(entity)->mover.id = capsule.id();
    }
    sc::Transform& mover() { return *world.get<sc::Transform>(expose ? capsule : entity); }
    void target(const char* name, an::Vec3 position, float facing) {
        an::WarpTarget t;
        t.name = jage::schema::intern(name);
        const sc::WorldPosition goal = sc::to_world(nullptr, position, yaw(facing));
        t.position = goal.ecef;
        t.rotation = goal.rotation;
        world.get<an::MotionWarp>(entity)->targets.push_back(t);
    }
    an::WarpTarget* find(const char* name) {
        an::MotionWarp* mw = world.get<an::MotionWarp>(entity);
        if (mw != nullptr) for (an::WarpTarget& t : mw->targets) if (t.name == jage::schema::intern(name)) return &t;
        return nullptr;
    }
    void step(double dt) {
        an::tick_world(world, dt);
        if (!expose) return;
        const an::RootMotion* r = world.get_read<an::RootMotion>(entity);
        sc::Transform& t = mover();
        t.position = an::add(t.position, an::qrotate(t.rotation, r->delta_position));
        t.rotation = an::qnormalize(an::qmul(t.rotation, r->delta_rotation));
    }
    [[nodiscard]] const an::Clip& clip() {
        const auto& clips = an::definition_of(world, entity)->clips;
        for (const an::Clip& c : clips) if (c.name == clip_name) return c;
        return clips[0];
    }
    // the clip time the last tick ended at (a clip that does not loop holds its end)
    float clip_time() {
        const auto d = an::definition_of(world, entity);
        const an::StateInfo info = an::current_state(*d, *world.get_read<an::AnimatorState>(entity), 0, std::span<const float>());
        return std::min(static_cast<float>(info.normalized_time), 1.0f) * clip().duration;
    }
};

struct Miss { float metres = 1e9f, degrees = 1e9f; };
// How far the mover is from where the target puts it now: the target carried on by the clip's own motion after the window.
Miss miss(Climber& c, const an::WarpTarget& t, float window_end) {
    const an::RootDelta after = an::root_motion(c.clip(), window_end, c.clip_time());
    const sc::Transform goal = sc::to_local(nullptr, {t.position, t.rotation});
    const an::Vec3 want = an::add(goal.position, an::qrotate(goal.rotation, after.position));
    const an::Quat facing = an::qmul(goal.rotation, after.rotation);
    const sc::Transform& m = c.mover();
    return Miss{an::length(an::sub(m.position, want)), degrees(an::qangle(an::qmul(an::qconj(facing), m.rotation)))};
}
// steps until the target's window lands (or gives up after two seconds)
Miss land(Climber& c, const char* name, float window_end, double dt) {
    for (int k = 0; k < static_cast<int>(2.0 / dt); ++k) {
        c.step(dt);
        const an::WarpTarget* t = c.find(name);
        if (t == nullptr || (t->result != an::WarpResult::Warping && t->result != an::WarpResult::None)) return t != nullptr && t->result == an::WarpResult::Landed ? miss(c, *t, window_end) : Miss{};
    }
    return Miss{};
}
void run_to_end(Climber& c, double dt) { for (int k = 0; k < static_cast<int>(1.5 / dt); ++k) c.step(dt); }

// Presents the climber placed under `parent` (the transform system's LocalToWorld) and returns its left hand's distance from `edge`.
float hand_miss(Climber& c, const an::Bone& parent, an::Vec3 edge) {
    const sc::Transform& t = c.mover();
    const an::Bone placed = an::compose(parent, an::Bone{t.position, t.rotation, t.scale});
    if (sc::LocalToWorld* l = c.world.get<sc::LocalToWorld>(c.entity)) l->value = sc::Mat4::trs(placed.t, placed.r, placed.s);
    an::present_world(c.world, 1.0f, 1.0f / 60.0f);
    const an::Skeleton rig = biped();
    an::Pose model;
    rig.to_model(an::last_pose(c.world, c.entity), model);
    return an::length(an::sub(an::compose(placed, model[static_cast<std::size_t>(rig.find("LeftHand"))]).t, edge));
}

// mantle targets: 3 cm to the left, 0.65 m ahead and `h` up from a start facing 0.3 rad, turned 8 degrees further
constexpr float kMantleYaw = 0.3f, kVaultYaw = -0.2f;
void mantle_targets(Climber& c, float h) {
    c.target("ledge", an::qrotate(yaw(kMantleYaw), {0.03f, h, 0.65f}), kMantleYaw + 8 * kPi / 180);
}
// vault targets: the top `h` up and 0.85 m ahead, the landing 2.1 m ahead and 5 cm to the left turned 15 degrees (the clip turns 10)
void vault_targets(Climber& c, float h) {
    c.target("vault_top", an::qrotate(yaw(kVaultYaw), {0, h, 0.85f}), kVaultYaw);
    c.target("vault_land", an::qrotate(yaw(kVaultYaw), {0.05f, 0, 2.1f}), kVaultYaw + 15 * kPi / 180);
}

}  // namespace

// A mantle authored for 1.5 m and a vault authored over 1 m land on targets 0.75 to 2.5 m up within 1 cm and 1 degree, at 30
// and 60 Hz; the mantle on a capsule a controller moves by RootMotion (Expose), the vault moving its own entity (Apply).
JAGE_TEST(warp, a_vault_and_a_mantle_land_on_targets_from_0_75_to_2_5_metres_within_a_centimetre_and_a_degree) {
    register_assets();
    Miss worst;
    worst.metres = worst.degrees = 0;
    for (const double hz : {30.0, 60.0}) for (const float h : kHeights) {
        const double dt = 1.0 / hz;
        Climber m(kMantleGraph, true, kMantleYaw);
        mantle_targets(m, h);
        const Miss ledge = land(m, "ledge", 0.8f, dt);
        Climber v(kVaultGraph, false, kVaultYaw);
        vault_targets(v, h);
        const Miss top = land(v, "vault_top", 0.4f, dt);
        const Miss down = land(v, "vault_land", 0.9f, dt);
        std::printf("    %2.0f Hz %.2f m: mantle %.4f mm %.4f deg, vault top %.4f mm %.4f deg, landing %.4f mm %.4f deg (scale y %.3f)\n", hz, static_cast<double>(h),
                    static_cast<double>(ledge.metres * 1000), static_cast<double>(ledge.degrees), static_cast<double>(top.metres * 1000), static_cast<double>(top.degrees),
                    static_cast<double>(down.metres * 1000), static_cast<double>(down.degrees), static_cast<double>(m.find("ledge")->scale.y));
        for (const Miss& x : {ledge, top, down}) { worst.metres = std::max(worst.metres, x.metres); worst.degrees = std::max(worst.degrees, x.degrees); }
    }
    std::printf("    worst: %.4f mm, %.4f deg\n", static_cast<double>(worst.metres * 1000), static_cast<double>(worst.degrees));
    JAGE_CHECK(worst.metres < 0.01f && worst.degrees < 1.0f);
}

// A target the window's scale, offset or turn limits cannot reach is refused with the axis and what it needed; the window then
// plays its root motion as the clip has it.
JAGE_TEST(warp, a_target_outside_the_windows_limits_is_refused_and_the_root_motion_plays_unwarped) {
    register_assets();
    const double dt = 1.0 / 60.0;
    Climber plain(kMantleGraph, true, kMantleYaw, false);
    run_to_end(plain, dt);
    struct Case { an::Vec3 at; float turn; an::WarpResult result; std::uint8_t axis; float asked; };
    // 4 m up needs a scale of 4 / 1.5 (max 2), 0.3 m aside an offset of 0.3 m (max 0.1), a quarter turn 90 degrees (max 45)
    const Case cases[] = {{{0, 4, 0.65f}, 0, an::WarpResult::RefusedScale, 1, 4.0f / 1.5f}, {{0.3f, 1.5f, 0.65f}, 0, an::WarpResult::RefusedOffset, 0, 0.3f},
                          {{0, 1.5f, 0.65f}, kPi / 2, an::WarpResult::RefusedTurn, 0, 90}};
    for (const Case& k : cases) {
        Climber c(kMantleGraph, true, kMantleYaw);
        c.target("ledge", an::qrotate(yaw(kMantleYaw), k.at), kMantleYaw + k.turn);
        run_to_end(c, dt);
        const an::WarpTarget* t = c.find("ledge");
        std::printf("    result %d axis %d asked %.4f (want %d, %d, %.4f)\n", static_cast<int>(t->result), static_cast<int>(t->axis), static_cast<double>(t->asked), static_cast<int>(k.result),
                    static_cast<int>(k.axis), static_cast<double>(k.asked));
        JAGE_CHECK(t->result == k.result && t->axis == k.axis && std::abs(t->asked - k.asked) < 1e-3f);
        JAGE_CHECK(std::memcmp(&c.mover(), &plain.mover(), sizeof(sc::Transform)) == 0);
    }
}

// The same target at 30 and 60 Hz: the root ends at the same place and facing, and outside the windows every tick's root
// motion is the clip's own, bit for bit.
JAGE_TEST(warp, the_landing_is_the_same_at_30_and_60_hz_and_outside_the_windows_root_motion_is_unchanged) {
    register_assets();
    Climber a(kVaultGraph, false, kVaultYaw), b(kVaultGraph, false, kVaultYaw);
    vault_targets(a, 2.25f);
    vault_targets(b, 2.25f);
    run_to_end(a, 1.0 / 30.0);
    run_to_end(b, 1.0 / 60.0);
    const float apart = an::length(an::sub(a.mover().position, b.mover().position)), turned = degrees(an::qangle(an::qmul(an::qconj(a.mover().rotation), b.mover().rotation)));
    std::printf("    30 against 60 Hz: %.4f mm, %.5f deg\n", static_cast<double>(apart * 1000), static_cast<double>(turned));
    JAGE_CHECK(apart < 0.001f && turned < 0.01f);
    // per tick at 60 Hz against the clip unwarped: ticks wholly outside both windows (0.1-0.4 s and 0.6-0.9 s) are equal
    Climber w(kVaultGraph, false, kVaultYaw), plain(kVaultGraph, false, kVaultYaw, false);
    vault_targets(w, 2.25f);
    int same = 0, outside = 0, inside_changed = 0;
    for (int k = 1; k <= 60; ++k) {
        w.step(1.0 / 60.0);
        plain.step(1.0 / 60.0);
        const an::RootMotion* x = w.world.get_read<an::RootMotion>(w.entity);
        const an::RootMotion* y = plain.world.get_read<an::RootMotion>(plain.entity);
        const bool equal = std::memcmp(x, y, sizeof(an::RootMotion)) == 0;
        const bool out = k <= 5 || (k >= 26 && k <= 35) || k >= 56;
        const bool in = (k >= 8 && k <= 23) || (k >= 38 && k <= 53);
        if (out) { ++outside; same += equal ? 1 : 0; }
        if (in) inside_changed += equal ? 0 : 1;
    }
    std::printf("    outside the windows %d of %d ticks equal; inside %d of 32 ticks warped\n", same, outside, inside_changed);
    JAGE_CHECK(outside == 20 && same == outside && inside_changed == 32);
}

// A client that predicts and rolls back three ticks every tick, the warp targets with the rest of the state, lands where the
// server does, bit for bit.
JAGE_TEST(warp, predicted_and_authoritative_paths_land_the_same_bit_for_bit) {
    register_assets();
    const double dt = 1.0 / 60.0;
    Climber server(kVaultGraph, false, kVaultYaw), client(kVaultGraph, false, kVaultYaw);
    vault_targets(server, 2.25f);
    vault_targets(client, 2.25f);
    run_to_end(server, dt);
    struct Saved { an::AnimatorState state; sc::Transform transform; an::RootMotion root; an::MotionWarp warp; };
    std::vector<Saved> history;
    int rollbacks = 0;
    const ecs::Entity e = client.entity;
    for (int k = 0; k < static_cast<int>(1.5 / dt); ++k) {
        client.step(dt);
        history.push_back(Saved{*client.world.get<an::AnimatorState>(e), *client.world.get<sc::Transform>(e), *client.world.get<an::RootMotion>(e), *client.world.get<an::MotionWarp>(e)});
        if (k < 3) continue;
        const Saved& confirmed = history[static_cast<std::size_t>(k - 3)];
        *client.world.get<an::AnimatorState>(e) = confirmed.state;
        *client.world.get<sc::Transform>(e) = confirmed.transform;
        *client.world.get<an::RootMotion>(e) = confirmed.root;
        *client.world.get<an::MotionWarp>(e) = confirmed.warp;
        for (int r = 0; r < 3; ++r) client.step(dt);
        ++rollbacks;
    }
    bool targets_equal = true;
    for (const char* name : {"vault_top", "vault_land"}) {
        const an::WarpTarget* s = server.find(name);
        const an::WarpTarget* c = client.find(name);
        targets_equal = targets_equal && s != nullptr && c != nullptr && s->result == an::WarpResult::Landed && same_target(*s, *c);
    }
    std::printf("    %d rollbacks; server at (%.6f, %.6f, %.6f)\n", rollbacks, static_cast<double>(server.mover().position.x), static_cast<double>(server.mover().position.y),
                static_cast<double>(server.mover().position.z));
    JAGE_CHECK(rollbacks > 80 && targets_equal && std::memcmp(&server.mover(), &client.mover(), sizeof(sc::Transform)) == 0);
}

// The mantle's left hand holds the ledge's edge (the target and the window's pin offset) while its pin runs, through two-bone IK.
JAGE_TEST(warp, a_windows_pin_holds_the_hand_on_the_targets_edge) {
    register_assets();
    const an::Skeleton rig = biped();
    const int hand = rig.find("LeftHand");
    Climber c(kMantleGraph, false, 0);
    c.target("ledge", {0, 1.5f, 0.65f}, 0);
    const an::Vec3 edge{0.15f, 1.5f, 0.55f};
    float held = 0, apart = 1e9f;
    int checked = 0;
    for (int k = 1; k <= 30; ++k) {
        c.step(1.0 / 60.0);
        // the presented world the transform system would write
        if (sc::LocalToWorld* l = c.world.get<sc::LocalToWorld>(c.entity)) l->value = sc::local_matrix(c.mover());
        an::present_world(c.world, 1.0f, 1.0f / 60.0f);
        an::Pose model;
        rig.to_model(an::last_pose(c.world, c.entity), model);
        const sc::Transform& t = c.mover();
        const an::Vec3 at = an::add(t.position, an::qrotate(t.rotation, model[static_cast<std::size_t>(hand)].t));
        const float d = an::length(an::sub(at, edge)), time = c.clip_time();
        if (time >= 0.3f - 1e-4f && time <= 0.4f + 1e-4f) { held = std::max(held, d); ++checked; }
        if (time < 0.25f - 1e-4f) apart = std::min(apart, d);
    }
    std::printf("    hand on the edge within %.3f mm over %d frames; before the pin at least %.0f mm away\n", static_cast<double>(held * 1000), checked, static_cast<double>(apart * 1000));
    JAGE_CHECK(checked == 7 && held < 0.005f && apart > 0.2f);
}

// A window whose clip stops playing before its end reads Interrupted.
JAGE_TEST(warp, a_window_left_before_its_end_reads_interrupted) {
    register_assets();
    Climber c(kMantleGraph, false, 0);
    c.target("ledge", {0, 2, 0.65f}, 0);
    for (int k = 0; k < 30; ++k) c.step(1.0 / 60.0);
    const bool warping = c.find("ledge")->result == an::WarpResult::Warping;
    JAGE_CHECK(an::play(*an::definition_of(c.world, c.entity), *c.world.get<an::AnimatorState>(c.entity), 0, "Mantle", 0));
    c.step(1.0 / 60.0);
    JAGE_CHECK(warping && c.find("ledge")->result == an::WarpResult::Interrupted);
}

// Warp windows survive the .clip.json, the compressed clip's bytes and a take's import setting; bad windows are named.
JAGE_TEST(warp, warp_windows_round_trip_through_clip_json_the_clip_bytes_and_take_settings) {
    an::ClipSource src;
    std::string error;
    JAGE_CHECK(load_source("mantle.clip.json", src, error));
    JAGE_CHECK(src.warp.size() == 1 && src.warp[0].target == "ledge" && src.warp[0].pin == "LeftHand" && src.warp[0].max_scale[1] == 2 && src.warp[0].min_scale[1] == 0.4f);
    an::ClipSource again;
    JAGE_CHECK(an::clip_from_json(an::clip_to_json(src), again, error) && j::write(jage::assets::warp_windows_to_json(again.warp)) == j::write(jage::assets::warp_windows_to_json(src.warp)));
    const an::Clip clip = an::compress(src, an::Compression{}, nullptr);
    an::Clip read;
    JAGE_CHECK(an::deserialize_clip(an::serialize_clip(clip), read) && j::write(jage::assets::warp_windows_to_json(read.warp)) == j::write(jage::assets::warp_windows_to_json(src.warp)));
    // a take's import setting
    j::Value settings;
    j::ParseError pe;
    JAGE_CHECK(j::parse(R"({"clips": {"Climb": {"loop": false, "warp": [{"target": "ledge", "start": 0.2, "end": 0.8, "max_scale": [2, 2.5, 2]}]}}})", settings, pe));
    jage::assets::ModelImportSettings ms;
    JAGE_CHECK(jage::assets::parse_model_import_settings(settings, ms, error) && ms.takes.size() == 1 && ms.takes[0].settings.warp.size() == 1 && ms.takes[0].settings.warp[0].max_scale[1] == 2.5f);
    j::Object written;
    jage::assets::write_model_import_settings(ms, written);
    JAGE_CHECK(j::write(j::Value(written)).find("\"warp\"") != std::string::npos);
    // what a bad window says
    const char* bad[][2] = {{R"([{"target": "x", "start": 0.5, "end": 0.2}])", "start must be 0 or more and end after it"}, {R"([{"target": "x", "start": 0, "end": 1, "scale": 2}])", "has no key scale"},
                            {R"([{"start": 0, "end": 1}])", "names no target"}, {R"([{"target": "x", "start": 0, "end": 1, "min_scale": [3, 1, 1]}])", "min_scale must not exceed max_scale"},
                            {R"([{"target": "x", "start": 0.2, "end": 0.5, "pin": "Hand", "pin_start": 0.1, "pin_end": 0.4}])", "the pin's time must lie in the window"}};
    for (const auto& b : bad) {
        j::Value v;
        std::vector<an::WarpWindow> out;
        std::string why;
        JAGE_CHECK(j::parse(b[0], v, pe) && !jage::assets::warp_windows_from_json(v, out, why) && why.find(b[1]) != std::string::npos);
    }
}

// Gameplay enters a climb by a transition: a run cross-fading into the mantle over 0.1, 0.25 and 0.4 s lands on the ledge,
// each tick taking the rest of the window from where the capsule is.
JAGE_TEST(warp, a_crossfade_into_the_warped_state_lands_on_the_target) {
    register_assets();
    const double dt = 1.0 / 60.0;
    Miss worst;
    worst.metres = worst.degrees = 0;
    for (const float fade : {0.1f, 0.25f, 0.4f}) {
        Climber c(kRunGraph, true, 0);
        for (int k = 0; k < 12; ++k) c.step(dt);
        c.target("ledge", an::add(c.mover().position, an::Vec3{0, 1.5f, 0.95f}), 0);
        JAGE_CHECK(an::cross_fade(*an::definition_of(c.world, c.entity), *c.world.get<an::AnimatorState>(c.entity), 0, "Mantle", fade, true));
        const Miss m = land(c, "ledge", 0.8f, dt);
        std::printf("    crossfade %.2f s: %.4f mm, %.4f deg, %s\n", static_cast<double>(fade), static_cast<double>(m.metres * 1000), static_cast<double>(m.degrees),
                    c.find("ledge")->result == an::WarpResult::Landed ? "Landed" : "not landed");
        worst.metres = std::max(worst.metres, m.metres);
        worst.degrees = std::max(worst.degrees, m.degrees);
    }
    JAGE_CHECK(worst.metres < 0.01f && worst.degrees < 1.0f);
}

// Two windows of one clip may not overlap: the load, the import and anim.clip.set_warp refuse it with both ranges.
JAGE_TEST(warp, overlapping_windows_are_refused_with_both_ranges) {
    j::Value v;
    j::ParseError pe;
    std::vector<an::WarpWindow> out;
    std::string why;
    JAGE_CHECK(j::parse(R"([{"target": "a", "start": 0.1, "end": 0.5}, {"target": "b", "start": 0.3, "end": 0.8}])", v, pe));
    JAGE_CHECK(!jage::assets::warp_windows_from_json(v, out, why));
    std::printf("    %s\n", why.c_str());
    JAGE_CHECK(why.find("warp window 1: 0.300-0.800 s overlaps warp window 0 (0.100-0.500 s)") != std::string::npos);
    // windows that meet are fine
    out.clear();
    JAGE_CHECK(j::parse(R"([{"target": "a", "start": 0.1, "end": 0.4}, {"target": "b", "start": 0.4, "end": 0.8}])", v, pe) && jage::assets::warp_windows_from_json(v, out, why) && out.size() == 2);
}

// Hit-stop or a pause (speed 0) inside a window: the target stays Warping and the pinned hand stays on the edge, then it lands.
JAGE_TEST(warp, a_paused_animator_inside_a_window_keeps_warping_and_its_pin) {
    register_assets();
    const double dt = 1.0 / 60.0;
    Climber c(kMantleGraph, false, 0);
    c.target("ledge", {0, 1.5f, 0.65f}, 0);
    for (int k = 0; k < 21; ++k) c.step(dt);
    c.world.get<an::Animator>(c.entity)->speed = 0;
    int warping = 0;
    float held = 0;
    for (int k = 0; k < 10; ++k) {
        c.step(dt);
        warping += c.find("ledge")->result == an::WarpResult::Warping ? 1 : 0;
        held = std::max(held, hand_miss(c, an::Bone{}, {0.15f, 1.5f, 0.55f}));
    }
    c.world.get<an::Animator>(c.entity)->speed = 1;
    const Miss m = land(c, "ledge", 0.8f, dt);
    std::printf("    paused 10 ticks at %.3f s: Warping in %d, hand within %.3f mm; landed %.4f mm\n", static_cast<double>(0.35f), warping, static_cast<double>(held * 1000), static_cast<double>(m.metres * 1000));
    JAGE_CHECK(warping == 10 && held < 0.005f && m.metres < 0.01f && m.degrees < 1.0f);
}

// A climber on a deck that moves and turns: the target is in the deck's space, and the pinned hand holds the edge in the world.
JAGE_TEST(warp, a_pin_holds_the_edge_of_a_target_on_a_moving_deck) {
    register_assets();
    Climber c(kMantleGraph, false, 0);
    const ecs::Entity deck = c.world.create<sc::Transform, sc::LocalToWorld>();
    JAGE_CHECK(ecs::set_parent(c.world, c.entity, deck));
    c.target("ledge", {0, 1.5f, 0.65f}, 0);
    an::Bone ship{{5, 0.5f, 3}, yaw(0.5f), {1, 1, 1}};
    float held = 0;
    int checked = 0;
    for (int k = 1; k <= 30; ++k) {
        c.step(1.0 / 60.0);
        ship.t.x += 0.02f;
        ship.r = an::qnormalize(an::qmul(ship.r, yaw(0.01f)));
        sc::Transform& d = *c.world.get<sc::Transform>(deck);
        d.position = ship.t;
        d.rotation = ship.r;
        c.world.get<sc::LocalToWorld>(deck)->value = sc::local_matrix(d);
        const float miss_now = hand_miss(c, ship, an::compose(ship, an::Bone{{0.15f, 1.5f, 0.55f}, {}, {1, 1, 1}}).t);
        const float time = c.clip_time();
        if (time >= 0.3f - 1e-4f && time <= 0.4f + 1e-4f) { held = std::max(held, miss_now); ++checked; }
    }
    std::printf("    on the deck: hand on the edge within %.3f mm over %d frames\n", static_cast<double>(held * 1000), checked);
    JAGE_CHECK(checked == 7 && held < 0.005f);
}

// two_bone_ik with the pole in the bend plane puts the tip on targets 0.1 to 0.5 m from it in any direction it can reach.
JAGE_TEST(warp, two_bone_ik_reaches_targets_a_large_turn_away_with_the_pole_in_the_bend_plane) {
    an::Skeleton s;
    s.names = {"shoulder", "elbow", "hand"};
    s.parents = {-1, 0, 1};
    s.rest = {an::Bone{{0, 1.4f, 0}, {}, {1, 1, 1}}, an::Bone{{0, -0.28f, 0.05f}, {}, {1, 1, 1}}, an::Bone{{0, -0.27f, -0.05f}, {}, {1, 1, 1}}};
    const an::Vec3 dirs[] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, -1}, {0.7071f, 0.7071f, 0}, {-0.7071f, 0.7071f, 0}, {0, 0.7071f, -0.7071f},
                             {0, 0.7071f, 0.7071f}, {-0.5774f, 0.5774f, 0.5774f}, {0.5774f, 0.5774f, -0.5774f}, {0.7071f, 0, 0.7071f}};
    float worst = 0;
    int solved = 0;
    for (const float reach : {0.1f, 0.2f, 0.35f, 0.5f}) for (const an::Vec3& dir : dirs) {
        an::PoseSpace p{&s, s.rest, {}};
        p.build();
        const an::Vec3 a = p.model[0].t, b = p.model[1].t, c = p.model[2].t;
        const an::Vec3 target = an::add(c, an::mul(dir, reach));
        const float span = an::length(an::sub(target, a));
        if (span > 0.54f || span < 0.05f) continue;
        const an::Vec3 line = an::sub(c, a);
        const an::Vec3 pole = an::normalize(an::sub(an::sub(b, a), an::mul(line, an::dot(an::sub(b, a), line) / an::dot(line, line))));
        an::two_bone_ik(p, 2, target, nullptr, pole, 1);
        worst = std::max(worst, an::length(an::sub(p.model[2].t, target)));
        ++solved;
    }
    std::printf("    %d targets, the tip at most %.4f mm from its target\n", solved, static_cast<double>(worst * 1000));
    JAGE_CHECK(solved >= 20 && worst < 1e-4f);
}

// The Expose path a game runs (the capsule the only mover): a client rolling back three ticks every tick, the capsule, the
// animator and the warp targets restored, lands where the server does, bit for bit.
JAGE_TEST(warp, predicted_and_authoritative_capsules_land_the_same_bit_for_bit) {
    register_assets();
    const double dt = 1.0 / 60.0;
    Climber server(kMantleGraph, true, kMantleYaw), client(kMantleGraph, true, kMantleYaw);
    mantle_targets(server, 2.25f);
    mantle_targets(client, 2.25f);
    run_to_end(server, dt);
    struct Saved { an::AnimatorState state; sc::Transform capsule; an::RootMotion root; an::MotionWarp warp; };
    std::vector<Saved> history;
    int rollbacks = 0;
    const ecs::Entity e = client.entity;
    for (int k = 0; k < static_cast<int>(1.5 / dt); ++k) {
        client.step(dt);
        history.push_back(Saved{*client.world.get<an::AnimatorState>(e), client.mover(), *client.world.get<an::RootMotion>(e), *client.world.get<an::MotionWarp>(e)});
        if (k < 3) continue;
        const Saved& confirmed = history[static_cast<std::size_t>(k - 3)];
        *client.world.get<an::AnimatorState>(e) = confirmed.state;
        client.mover() = confirmed.capsule;
        *client.world.get<an::RootMotion>(e) = confirmed.root;
        *client.world.get<an::MotionWarp>(e) = confirmed.warp;
        for (int r = 0; r < 3; ++r) client.step(dt);
        ++rollbacks;
    }
    const an::WarpTarget* st = server.find("ledge");
    const an::WarpTarget* ct = client.find("ledge");
    std::printf("    %d rollbacks; capsule at (%.6f, %.6f, %.6f)\n", rollbacks, static_cast<double>(server.mover().position.x), static_cast<double>(server.mover().position.y),
                static_cast<double>(server.mover().position.z));
    JAGE_CHECK(rollbacks > 80 && st != nullptr && ct != nullptr && st->result == an::WarpResult::Landed && same_target(*st, *ct));
    JAGE_CHECK(std::memcmp(&server.mover(), &client.mover(), sizeof(sc::Transform)) == 0);
}

// Retargeting carries a window's pin to the target rig's bone in its slot; a pinned bone the retarget does not map loses the pin.
JAGE_TEST(warp, retargeting_maps_a_windows_pin_to_the_target_rigs_bone_or_drops_it) {
    const an::Skeleton rig = biped();
    an::Avatar source;
    source.name = "biped";
    source.skeleton = rig;
    source.map = {{"Hips", "Hips"}, {"LeftUpperArm", "LeftUpperArm"}, {"LeftLowerArm", "LeftLowerArm"}, {"LeftHand", "LeftHand"}};
    an::Avatar target;
    target.name = "mannequin";
    target.skeleton = biped();
    for (std::string& n : target.skeleton.names) {
        if (n == "Hips") n = "pelvis";
        else if (n == "LeftUpperArm") n = "upperarm_l";
        else if (n == "LeftLowerArm") n = "lowerarm_l";
        else if (n == "LeftHand") n = "hand_l";
        else if (n == "Head") n = "head";
    }
    target.map = {{"Hips", "pelvis"}, {"LeftUpperArm", "upperarm_l"}, {"LeftLowerArm", "lowerarm_l"}, {"LeftHand", "hand_l"}};
    const an::Clip clip = fixture_clip("mantle.clip.json", rig);
    an::Clip head = clip;
    head.warp[0].pin = "Head";
    const an::ClipSource baked = an::bake_retargeted(clip, source, target);
    const an::ClipSource lost = an::bake_retargeted(head, source, target);
    std::printf("    pin LeftHand -> '%s', pin Head -> '%s'\n", baked.warp[0].pin.c_str(), lost.warp[0].pin.c_str());
    JAGE_CHECK(baked.warp.size() == 1 && baked.warp[0].pin == "hand_l" && lost.warp.size() == 1 && lost.warp[0].pin.empty());
}
