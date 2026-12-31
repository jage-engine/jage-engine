// Locomotion warping for a capsule the game moves (manual chapter 32, "Locomotion warping"): stride warp, orientation warp, foot lock.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "matching_rig.hpp"
#include "jage/animation/animator.hpp"
#include "jage/character/third_person.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/modifiers.hpp"
#include "jage/animation/override.hpp"
#include "jage/animation/system.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/animation/tools.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/replication/codec.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace sc = jage::scene;

namespace {

constexpr float kCycle = 1.0f;        // seconds of one walk cycle
constexpr float kStance = 0.6f;       // the share of the cycle a foot is planted
constexpr float kHalfStride = 0.25f;  // the planted foot runs from +kHalfStride to -kHalfStride under the hips
constexpr float kClipSpeed = 2 * kHalfStride / (kStance * kCycle);
constexpr float kAnkle = 0.08f;
constexpr int kRate = 60;
constexpr float kStep = 1.0f / 60.0f;

// a biped facing +z, its left at +x, the hips 0.86 m up with the knees a little bent
an::Skeleton biped() {
    an::Skeleton s;
    s.names = {"root", "Hips", "Spine", "Chest", "Neck", "Head", "LeftUpperLeg", "LeftLowerLeg", "LeftFoot", "RightUpperLeg", "RightLowerLeg", "RightFoot"};
    s.parents = {-1, 0, 1, 2, 3, 4, 1, 6, 7, 1, 9, 10};
    auto at = [](float x, float y, float z) { return an::Bone{{x, y, z}, {}, {1, 1, 1}}; };
    s.rest = {at(0, 0, 0), at(0, 0.86f, 0), at(0, 0.15f, 0), at(0, 0.2f, 0), at(0, 0.2f, 0), at(0, 0.1f, 0),
              at(0.1f, 0, 0), at(0, -0.42f, 0), at(0, -0.42f, 0), at(-0.1f, 0, 0), at(0, -0.42f, 0), at(0, -0.42f, 0)};
    return s;
}

// a foot's phase in its own cycle: planted in [0, kStance), in the air after it; the right foot runs half a cycle later
float foot_phase(float cycle_phase, int side) { const float p = cycle_phase + (side == 0 ? 0.0f : 0.5f); return p - std::floor(p); }
bool planted(float cycle_phase, int side) { return foot_phase(cycle_phase, side) < kStance; }

an::Vec3 foot_target(float cycle_phase, int side) {
    const float p = foot_phase(cycle_phase, side);
    const float x = side == 0 ? 0.1f : -0.1f;
    if (p < kStance) return {x, kAnkle, kHalfStride - 2 * kHalfStride * p / kStance};
    const float u = (p - kStance) / (1 - kStance);
    return {x, kAnkle + 0.12f * std::sin(3.14159265f * u), -kHalfStride * std::cos(3.14159265f * u)};
}

struct WalkOptions { bool travel = false; bool curves = true; bool markers = true; bool idle = false; float stance_lift = 0; float toe_lift = 0; float toes = 0; float roll = 0; float bob = 0; an::Quat rest{}; bool stands = false; float strike = 0; };

constexpr float kPitch = 0.6f;  // radians the heel has turned up when the toes leave the ground

// the hips are lowest between two steps
float bob_at(const WalkOptions& o, float t) { return -o.bob * std::cos(4 * 3.14159265f * (t / kCycle - 0.55f)); }

// the walk: both legs solved to their foot paths per frame; with `travel` the root carries the clip's speed along +z
an::Clip walk_clip(const an::Skeleton& rig, const WalkOptions& o) {
    an::ClipSource src;
    src.name = "Walk";
    src.duration = kCycle;
    src.sample_rate = static_cast<float>(kRate);
    src.settings.loop = true;
    const int frames = static_cast<int>(kCycle * static_cast<float>(kRate));
    const char* leg_bones[2][3] = {{"LeftUpperLeg", "LeftLowerLeg", "LeftFoot"}, {"RightUpperLeg", "RightLowerLeg", "RightFoot"}};
    std::vector<an::BoneCurves> curves(6);
    for (int side = 0; side < 2; ++side) for (int b = 0; b < 3; ++b) { curves[static_cast<std::size_t>(side * 3 + b)].bone = leg_bones[side][b]; curves[static_cast<std::size_t>(side * 3 + b)].has_r = true; }
    for (int k = 0; k <= frames; ++k) {
        const float t = static_cast<float>(k) / static_cast<float>(kRate);
        an::PoseSpace ps{&rig, rig.rest, {}};
        ps.local[1].t.y += bob_at(o, t);
        ps.build();
        for (int side = 0; side < 2; ++side) {
            an::Quat flat{};
            an::Vec3 target = foot_target(t / kCycle, side);
            const float phase = foot_phase(t / kCycle, side);
            if (phase < kStance) target.y += o.stance_lift * std::sin(3.14159265f * phase / kStance);
            target.y += phase < kStance ? o.toe_lift * std::fabs(2 * phase / kStance - 1) : o.toe_lift;
            if (o.strike != 0) {
                // down on the toes (above 0) or on the heel, flat within a tenth of the cycle
                const float u = phase < 0.1f ? 1 - phase / 0.1f : phase > 0.85f ? (phase - 0.85f) / 0.15f : 0.0f;
                const an::Vec3 on = o.strike > 0 ? an::Vec3{0, -0.06f, o.toes} : an::Vec3{0, -kAnkle, -0.05f};
                flat = an::qaxis_angle({1, 0, 0}, o.strike * u);
                target = an::add(target, an::sub(on, an::qrotate(flat, on)));
            }
            if (o.roll > 0 && phase >= kStance) {
                // over the toes, which stay on the ground at the clip's speed, then the swing
                const auto rolled = [&](float u) {
                    const an::Quat q = an::qaxis_angle({1, 0, 0}, kPitch * u);
                    const an::Vec3 ball{target.x, kAnkle - 0.06f, -kHalfStride + o.toes - kClipSpeed * kCycle * o.roll * u};
                    return an::Bone{an::sub(ball, an::qrotate(q, {0, -0.06f, o.toes})), q, {1, 1, 1}};
                };
                const float u = (phase - kStance) / o.roll, v = (phase - kStance - o.roll) / (1 - kStance - o.roll);
                const an::Bone at = rolled(std::min(1.0f, u));
                target = at.t;
                flat = at.r;
                if (v > 0) {
                    const float s = v * v * (3 - 2 * v);
                    target = an::add(an::lerp(at.t, {at.t.x, kAnkle, kHalfStride}, s), {0, 0.08f * std::sin(3.14159265f * v), 0});
                    flat = an::qnlerp(at.r, {}, s);
                }
            }
            an::two_bone_ik(ps, rig.find(leg_bones[side][2]), target, &flat, {0, 0, 1}, 1);
        }
        for (int side = 0; side < 2; ++side) for (int b = 0; b < 3; ++b) {
            const an::Quat q = ps.local[static_cast<std::size_t>(rig.find(leg_bones[side][b]))].r;
            const float v[4] = {q.x, q.y, q.z, q.w};
            for (int c = 0; c < 4; ++c) curves[static_cast<std::size_t>(side * 3 + b)].r[c].keys.push_back(an::CurveKey{t, v[c], 0, 0, false});
        }
    }
    for (an::BoneCurves& bc : curves) {
        for (int c = 0; c < 4; ++c) for (std::size_t k = 0; k + 1 < bc.r[c].keys.size(); ++k) {
            const float slope = (bc.r[c].keys[k + 1].value - bc.r[c].keys[k].value) * static_cast<float>(kRate);
            bc.r[c].keys[k].out_slope = slope;
            bc.r[c].keys[k + 1].in_slope = slope;
        }
        src.bones.push_back(bc);
    }
    if (o.bob > 0) {
        an::BoneCurves hips;
        hips.bone = "Hips";
        hips.has_t = true;
        for (int k = 0; k <= frames; ++k) {
            const float t = static_cast<float>(k) / static_cast<float>(kRate);
            hips.t[0].keys.push_back(an::CurveKey{t, 0, 0, 0, false});
            hips.t[1].keys.push_back(an::CurveKey{t, 0.86f + bob_at(o, t), 0, 0, false});
            hips.t[2].keys.push_back(an::CurveKey{t, 0, 0, 0, false});
        }
        src.bones.insert(src.bones.begin(), hips);
    }
    if (o.travel) {
        an::BoneCurves root;
        root.bone = "root";
        root.has_t = true;
        for (int k = 0; k <= frames; ++k) {
            const float t = static_cast<float>(k) / static_cast<float>(kRate);
            root.t[0].keys.push_back(an::CurveKey{t, 0, 0, 0, false});
            root.t[1].keys.push_back(an::CurveKey{t, 0, 0, 0, false});
            root.t[2].keys.push_back(an::CurveKey{t, kClipSpeed * t, kClipSpeed, kClipSpeed, false});
        }
        if (o.rest.w != 1) {
            root.has_r = true;
            const float v[4] = {o.rest.x, o.rest.y, o.rest.z, o.rest.w};
            for (const float t : {0.0f, kCycle}) for (int c = 0; c < 4; ++c) root.r[c].keys.push_back(an::CurveKey{t, v[c], 0, 0, false});
        }
        src.bones.insert(src.bones.begin(), root);
        src.root_bone = "root";
    }
    if (o.curves) for (int side = 0; side < 2; ++side) {
        an::PropertyCurve pc;
        pc.path = side == 0 ? ":FootLock.left_contact" : ":FootLock.right_contact";
        for (int k = 0; k <= frames; ++k) pc.curve.keys.push_back(an::CurveKey{static_cast<float>(k) / static_cast<float>(kRate), planted(static_cast<float>(k) / static_cast<float>(frames), side) ? 1.0f : 0.0f, 0, 0, true});
        src.properties.push_back(pc);
    }
    if (o.markers) {
        src.markers.push_back(an::ClipMarker{0, "plant.L"});
        src.markers.push_back(an::ClipMarker{kStance * kCycle, "lift.L"});
        src.markers.push_back(an::ClipMarker{0.5f * kCycle, "plant.R"});
        src.markers.push_back(an::ClipMarker{(kStance - 0.5f) * kCycle, "lift.R"});
    }
    return an::compress(src, an::Compression{}, &rig);
}

// a stand: the rest pose for one second, no contact curve, no marker, no travel
an::Clip idle_clip(const an::Skeleton& rig) {
    an::ClipSource src;
    src.name = "Idle";
    src.duration = 1;
    src.sample_rate = static_cast<float>(kRate);
    src.settings.loop = true;
    an::BoneCurves spine;
    spine.bone = "Spine";
    spine.has_r = true;
    for (const float t : {0.0f, 1.0f}) for (int c = 0; c < 4; ++c) spine.r[c].keys.push_back(an::CurveKey{t, c == 3 ? 1.0f : 0.0f, 0, 0, false});
    src.bones.push_back(spine);
    return an::compress(src, an::Compression{}, &rig);
}

// one state playing the walk, its speed times the parameter Rate; with `idle` a stand before it that Speed above 0.5 leaves
an::Graph walk_graph(std::uint64_t clip, std::uint64_t idle) {
    an::Graph g;
    g.name = "walk";
    g.parameters.push_back(an::Parameter{"Rate", an::ParameterType::Float, 1});
    g.parameters.push_back(an::Parameter{"Speed", an::ParameterType::Float, 0});
    char id[17];
    an::Layer l;
    l.name = "Base Layer";
    an::Machine m;
    m.name = l.name;
    m.path = l.name;
    if (idle != 0) {
        std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(idle));
        g.motions.push_back(an::Motion{"Idle", id, an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
        an::State stand;
        stand.name = "Idle";
        stand.path = "Base Layer.Idle";
        stand.motion = 0;
        an::Transition go;
        go.destination = "Walk";
        go.conditions.push_back(an::Condition{an::ConditionMode::Greater, "Speed", 0.5f, -1});
        go.duration = 0.2f;
        stand.transitions.push_back(go);
        l.states.push_back(stand);
        m.states.push_back(0);
    }
    std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(clip));
    g.motions.push_back(an::Motion{"Walk", id, an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
    an::State s;
    s.name = "Walk";
    s.path = "Base Layer.Walk";
    s.motion = static_cast<int>(g.motions.size()) - 1;
    s.speed_parameter = "Rate";
    if (idle != 0) {
        an::Transition back;
        back.destination = "Idle";
        back.conditions.push_back(an::Condition{an::ConditionMode::Less, "Speed", 0.5f, -1});
        back.duration = 0.2f;
        s.transitions.push_back(back);
    }
    m.states.push_back(static_cast<int>(l.states.size()));
    l.states.push_back(s);
    m.default_state = 0;
    l.machines.push_back(m);
    g.layers.push_back(l);
    an::Graph resolved;
    std::vector<std::string> issues;
    (void)an::graph_from_json(an::graph_to_json(g), resolved, issues);
    return resolved;
}

constexpr std::uint64_t kGraph = 0x7b00, kAvatar = 0x7b01, kClip = 0x7b10, kIdle = 0x7b11;

// A walker: the biped on a capsule the test moves, as a game's controller would.
struct Walker {
    ecs::World world;
    ecs::Entity entity;
    an::Skeleton rig = biped();
    an::Vec3 position{};
    int steps = 0;
    // `fresh` registers the walk anew; a twin beside a running walker shares what that one registered
    explicit Walker(const WalkOptions& o = {}, bool fresh = true) {
        rig.rest[0].r = o.rest;
        rig.rest[1].r = an::qconj(o.rest);
        rig.rest[1].t = an::qrotate(rig.rest[1].r, rig.rest[1].t);
        if (o.toes > 0) for (const int side : {0, 1}) {
            rig.names.push_back(side == 0 ? "LeftToes" : "RightToes");
            rig.parents.push_back(rig.find(side == 0 ? "LeftFoot" : "RightFoot"));
            rig.rest.push_back(an::Bone{{0, -0.06f, o.toes}, {}, {1, 1, 1}});
        }
        if (o.stands) rig.rest[1].t.y += kAnkle - 0.02f;  // the rest pose has the ankles at kAnkle, too
        if (fresh) {
            an::reset_system();
            an::link_animation_components();
            an::register_clip(kClip, walk_clip(rig, o));
            an::Avatar avatar;
            avatar.name = "biped";
            avatar.skeleton = rig;
            an::register_avatar(kAvatar, avatar);
            if (o.idle) an::register_clip(kIdle, idle_clip(rig));
            an::register_graph(kGraph, walk_graph(kClip, o.idle ? kIdle : 0));
        }
        entity = world.create<an::Animator, sc::Transform, sc::LocalToWorld>();
        an::Animator* a = world.get<an::Animator>(entity);
        a->graph.id = kGraph;
        a->avatar.id = kAvatar;
        if (o.travel) { a->apply_root_motion = true; a->root_motion_mode = an::RootMotionMode::Expose; }
    }
    // the graph's parameter Speed: above 0.5 the stand becomes the walk
    void speed(float v) { (void)an::set_parameter(*an::definition_of(world, entity), *world.get<an::AnimatorState>(entity), 1, v); }
    template <typename T> T& add() { (void)world.add(entity, ecs::type_id<T>()); return *world.get<T>(entity); }
    // the capsule covers `velocity` for one step, the animator ticks and poses
    void step(an::Vec3 velocity) {
        position = an::add(position, an::mul(velocity, kStep));
        if (auto* m = world.get<an::CapsuleMotion>(entity)) m->velocity = velocity;
        present();
    }
    void present() {
        world.get<sc::Transform>(entity)->position = position;
        world.get<sc::LocalToWorld>(entity)->value = sc::Mat4::translation(position.x, position.y, position.z);
        an::tick_world(world, static_cast<double>(kStep));
        an::present_world(world, 1.0f, kStep);
        ++steps;
    }
    [[nodiscard]] float phase() const { const float p = static_cast<float>(steps) * kStep / kCycle; return p - std::floor(p); }
    [[nodiscard]] an::Pose model() const {
        an::Pose m;
        rig.to_model(an::last_pose(world, entity), m);
        return m;
    }
    [[nodiscard]] an::Vec3 hips_world() const { return an::add(position, model()[1].t); }
    [[nodiscard]] an::Vec3 foot_world(int side) const { return an::add(position, model()[static_cast<std::size_t>(rig.find(side == 0 ? "LeftFoot" : "RightFoot"))].t); }
};

JAGE_TEST(locomotion, a_third_person_graph_blends_idle_and_walk_without_a_database) {
    Walker w(WalkOptions{.idle = true});
    auto graph = walk_graph(kClip, kIdle);
    auto& blend = graph.motions.emplace_back();
    blend.parameter = "Speed";
    blend.param = 1;
    blend.children.resize(2);
    blend.children[1].motion = 1;
    blend.children[1].threshold = 2;
    graph.layers[0].states[0].motion = 2;
    graph.layers[0].states[0].transitions.clear();
    an::register_graph(kGraph, graph);
    auto& state = w.add<an::AnimatorState>();
    jage::character::ThirdPerson body;
    body.velocity = {0, 0, 1};
    jage::character::GraphParameters cache;
    jage::character::drive_animation(w.world, w.entity, body, kStep, cache);
    jage::character::drive_animation(w.world, w.entity, body, kStep, cache);
    JAGE_CHECK(cache.entries.size() == 1 && cache.entries[0].index[0] >= 0);
    const auto d = an::definition_of(w.world, w.entity);
    std::vector<an::ClipWeight> weights;
    an::motion_weights(*d, 2, {state.parameters.data(), state.parameters.size()}, 1, weights);
    JAGE_CHECK(weights.size() == 2 && weights[0].weight == 0.5f && weights[1].weight == 0.5f);
    w.step(body.velocity);
    JAGE_CHECK(an::last_pose(w.world, w.entity).size() == w.rig.size());
}

JAGE_TEST(locomotion, a_third_person_stance_holds_across_a_split_step_on_a_grade) {
    Walker w;
    w.add<an::FootLock>().enabled = false;
    auto& placement = w.add<an::FootPlacement>();
    placement.enabled = false;
    placement.foot_height = kAnkle;
    const auto height = [](an::Vec3 p) { return p.z * 0.04f + (p.x > 0 ? 0.045f : 0); };
    an::set_ground_probe([height](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
        hit = {from.x, height(from), from.z};
        normal = an::normalize(an::Vec3{0, 1, -0.04f});
        return hit.y <= from.y && hit.y >= to.y;
    });
    jage::character::ThirdPerson body;
    body.velocity = {0, 0.04f * kClipSpeed * 0.7f, kClipSpeed * 0.7f};
    body.air = jage::character::AirPhase::Ground;
    float drift = 0, gap = 0;
    an::Vec3 anchor[2]{};
    bool held[2]{};
    jage::character::GraphParameters cache;
    for (int i = 0; i < 2 * kRate; ++i) {
        jage::character::drive_animation(w.world, w.entity, body, kStep, cache);
        w.step(body.velocity);
        for (int side = 0; side < 2; ++side) {
            const float p = foot_phase(w.phase(), side);
            const bool inside = p > 0.02f && p < kStance - 0.02f;
            const auto foot = w.foot_world(side);
            if (inside && !held[side]) anchor[side] = foot;
            if (inside) {
                drift = std::max(drift, std::hypot(foot.x - anchor[side].x, foot.z - anchor[side].z));
                gap = std::max(gap, std::abs(foot.y - height(foot) - kAnkle));
            }
            held[side] = inside;
        }
    }
    an::set_ground_probe({});
    std::printf("    split step on grade, drift %.6f m, height error %.6f m\n", static_cast<double>(drift), static_cast<double>(gap));
    JAGE_CHECK(drift < 0.002f && gap < 0.002f);
}

// A retargeted contact can have residual vertical motion, even on a level tread.
void walk_up_step(float factor, float degrees, an::FootContactSource source) {
    const float yaw = degrees * 3.14159265f / 180.0f;
    const an::Vec3 along{std::sin(yaw), 0, std::cos(yaw)}, across{along.z, 0, -along.x};
    const float speed = factor * kClipSpeed;
    const auto height = [along, speed](an::Vec3 p) {
        const float distance = an::dot(p, along);
        return distance * 0.08f + (distance > 0.85f * speed ? 0.12f : 0.0f);
    };
    Walker w(WalkOptions{.travel = true, .curves = source == an::FootContactSource::Curves, .stance_lift = 0.018f});
    w.add<an::CapsuleMotion>();
    w.add<an::OrientationWarp>().rate = 0;
    w.add<an::StrideWarp>();
    w.add<an::FootLock>().source = source;
    w.add<an::FootPlacement>().foot_height = kAnkle;
    an::set_ground_probe([height, along](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
        hit = {from.x, height(from), from.z};
        normal = an::normalize(an::Vec3{-0.08f * along.x, 1, -0.08f * along.z});
        return hit.y <= from.y && hit.y >= to.y;
    });
    jage::character::ThirdPerson body;
    body.air = jage::character::AirPhase::Ground;
    body.velocity = an::mul(along, speed);
    an::Vec3 anchor[2]{};
    bool held[2]{};
    float drift = 0, gap = 0, lateral = 0, swing[2]{};
    jage::character::GraphParameters cache;
    for (int tick = 0; tick < 2 * kRate; ++tick) {
        jage::character::drive_animation(w.world, w.entity, body, kStep, cache);
        w.position = an::add(w.position, an::mul(body.velocity, kStep));
        w.position.y = height(w.position);
        w.present();
        const auto pose = w.model();
        JAGE_CHECK(an::length(an::sub(an::qrotate(pose[3].r, {0, 0, 1}), {0, 0, 1})) < 0.001f);
        for (int side = 0; side < 2; ++side) {
            const float phase = foot_phase(w.phase(), side);
            const auto foot = w.foot_world(side);
            const float clearance = foot.y - height(foot) - kAnkle;
            if (phase > kStance) swing[side] = std::max(swing[side], clearance);
            const bool inside = phase > 0.02f && phase < kStance - 0.02f;
            if (inside && !held[side]) anchor[side] = foot;
            if (inside) {
                drift = std::max(drift, an::length(an::sub(foot, anchor[side])));
                gap = std::max(gap, std::abs(clearance));
                lateral = std::max(lateral, std::abs(an::dot(foot, across) - (side == 0 ? 0.1f : -0.1f)));
            }
            held[side] = inside;
        }
    }
    an::set_ground_probe({});
    std::printf("    %.1fx at %.0f degrees: drift %.6f m, height error %.6f m, lateral error %.6f m\n",
                static_cast<double>(factor), static_cast<double>(degrees), static_cast<double>(drift), static_cast<double>(gap), static_cast<double>(lateral));
    JAGE_CHECK(drift < 0.002f && gap < 0.002f && lateral < 0.002f);
    JAGE_CHECK(swing[0] > 0.1f && swing[1] > 0.1f);
}

JAGE_TEST(locomotion, a_third_person_stride_holds_curve_contacts_up_a_step_at_three_speeds) {
    for (float factor : {0.5f, 1.0f, 1.5f}) walk_up_step(factor, 0, an::FootContactSource::Curves);
}

JAGE_TEST(locomotion, a_third_person_strafe_holds_marker_contacts_up_a_step_at_45_and_90_degrees) {
    for (float degrees : {45.0f, 90.0f}) walk_up_step(1, degrees, an::FootContactSource::Markers);
}

// Two treads a cycle, up and down a flight: the swinging foot goes over the edges, it neither jumps by a riser nor sinks into one.
JAGE_TEST(locomotion, a_swinging_foot_goes_over_the_risers_of_a_flight) {
    constexpr float kTread = 0.28f, kRiser = 0.17f, kSpeed = 2 * kTread / kCycle;
    for (const auto [way, depth] : {std::pair{1.0f, 0.6f}, {-1.0f, 0.6f}, {1.0f, 0.28f}, {-1.0f, 0.28f}}) {
        const auto height = [way](an::Vec3 p) { return way * kRiser * std::floor((p.z + 0.14f) / kTread); };
        Walker w(WalkOptions{.travel = true});
        w.add<an::CapsuleMotion>();
        w.add<an::StrideWarp>();
        w.add<an::FootLock>();
        auto& placement = w.add<an::FootPlacement>();
        placement.foot_height = kAnkle;
        placement.probe_depth = depth;  // from the standing foot: a lifted one keeps its ground
        an::set_ground_probe([height](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
            hit = {from.x, height(from), from.z};
            normal = {0, 1, 0};
            return hit.y <= from.y && hit.y >= to.y;
        });
        float jump = 0, sunk = 0, stance = 0, last[2]{};
        for (int i = 0; i < 4 * kRate; ++i) {
            w.position.z += kSpeed * kStep;
            w.position.y = height(w.position);
            w.world.get<an::CapsuleMotion>(w.entity)->velocity = {0, 0, kSpeed};
            w.present();
            for (int side = 0; side < 2; ++side) {
                const float phase = foot_phase(w.phase(), side), clip = foot_target(w.phase(), side).y - kAnkle;
                const auto foot = w.foot_world(side);
                const float over = foot.y - height(foot) - kAnkle, still = foot.y - clip;
                if (i >= kRate) {
                    jump = std::max(jump, std::abs(still - last[side]));
                    sunk = std::max(sunk, -over);
                    if (phase > 0.75f * kStance && phase < kStance - 0.02f) stance = std::max(stance, std::abs(over));
                }
                last[side] = still;
            }
        }
        an::set_ground_probe({});
        std::printf("    %s, probed %.2f m deep: %.4f m a frame beside the clip, %.4f m into a tread, %.5f m off it at the end of a stance\n", way > 0 ? "up" : "down", static_cast<double>(depth), static_cast<double>(jump), static_cast<double>(sunk), static_cast<double>(stance));
        JAGE_CHECK(jump < 0.04f && sunk < 0.02f && stance < 0.001f);
    }
}

// A capsule goes down a riser within a few frames and rolls up one: the hips follow the treads evenly, and a landing foot still reaches its place. A lift takes the body along.
JAGE_TEST(locomotion, the_hips_go_down_and_up_a_flight_without_a_bounce) {
    constexpr float kTread = 0.36f, kRiser = 0.17f, kRound = 0.3f, kSpeed = 0.68f;
    float at_once = 0;
    for (const float way : {1.0f, -1.0f}) for (const float settle : {0.0f, 0.08f, 0.12f}) {
        const auto height = [way](float z) { return way * kRiser * std::floor(z / kTread); };
        // the foot of the capsule over the edges
        const auto capsule = [height](float z) {
            float y = height(z);
            for (const float side : {-1.0f, 1.0f}) for (int k = 0; k < 2; ++k) {
                const float edge = kTread * (std::floor(z / kTread) + (side > 0 ? 1.0f + static_cast<float>(k) : -static_cast<float>(k))), off = std::abs(edge - z);
                if (off < kRound) y = std::max(y, height(edge + side * 0.01f) - kRound + std::sqrt(kRound * kRound - off * off));
            }
            return y;
        };
        Walker w(WalkOptions{.travel = true, .toes = 0.12f});
        w.add<an::CapsuleMotion>();
        w.add<an::StrideWarp>();
        w.add<an::FootLock>();
        auto& placement = w.add<an::FootPlacement>();
        placement.foot_height = kAnkle;
        placement.settle = settle;
        an::set_ground_probe([height](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
            hit = {from.x, height(from.z), from.z};
            normal = {0, 1, 0};
            return std::abs(to.y - from.y) > std::abs(to.z - from.z) && hit.y <= from.y && hit.y >= to.y;
        });
        float back = 0, best = -100, fell = 0, off = 0, last = 0, speed = 0;
        for (int i = 0; i < 8 * kRate; ++i) {
            w.position.z += kSpeed * kStep;
            w.position.y = capsule(w.position.z);
            w.world.get<an::CapsuleMotion>(w.entity)->velocity = {0, 0, kSpeed};
            w.present();
            const float hips = w.hips_world().y, now = (hips - last) / kStep;
            if (i >= 2 * kRate) {
                best = std::max(best, way * hips);
                back = std::max(back, best - way * hips);
                fell = std::max(fell, (speed - now) / kStep);
                for (int side = 0; side < 2; ++side) {
                    const float phase = foot_phase(w.phase(), side);
                    const auto foot = w.foot_world(side);
                    if (phase > 0.05f && phase < kStance - 0.05f) off = std::max(off, std::min(std::abs(foot.y - kAnkle - height(foot.z)), std::abs(foot.y - kAnkle - height(foot.z + 0.15f))));
                }
            }
            last = hips;
            speed = now;
        }
        std::printf("    %s, settle %.2f s: the hips go %.4f m against the way, fall with %.1f m/s2 at most, a standing foot %.4f m off its tread\n", way > 0 ? "up" : "down", static_cast<double>(settle), static_cast<double>(back), static_cast<double>(fell), static_cast<double>(off));
        if (settle == 0) at_once = off;
        else JAGE_CHECK(back < 0.015f && fell < 10 && off < at_once + 0.001f);
    }
    an::set_ground_probe({});
}

// The drawn ground's relief under feet (manual 42, "Relief"): the capsule walks level over ruts it does not know, the feet stand in them.
struct Rut {
    float depth = 0.2f, half = 0.17f, wall = 0.1f, every = 0.93f;
    [[nodiscard]] float operator()(float along) const {
        const float at = std::abs(along - std::round(along / every) * every);
        const float t = std::clamp((half + wall - at) / wall, 0.0f, 1.0f);
        return -depth * t * t * (3 - 2 * t);
    }
};
JAGE_TEST(locomotion, a_walker_crosses_ruts_its_capsule_does_not_know) {
    constexpr float kSpeed = 1.1f;
    for (const float depth : {0.05f, 0.1f, 0.15f, 0.2f, 0.25f, 0.3f}) {
        const Rut rut{.depth = depth};
        an::set_ground_probe([](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
            hit = {from.x, 0, from.z};
            normal = {0, 1, 0};
            return std::abs(to.y - from.y) > std::abs(to.z - from.z) && from.y >= 0 && to.y <= 0;
        });
        an::set_ground_relief([rut](jage::ecs::World&) -> an::GroundRelief {
            return [rut](double, double z, float& ground, float& height) { ground = 0; height = rut(static_cast<float>(z)); return true; };
        });
        Walker w(WalkOptions{.travel = true, .toes = 0.12f});
        w.add<an::CapsuleMotion>();
        w.add<an::StrideWarp>();
        w.add<an::FootLock>();
        auto& placement = w.add<an::FootPlacement>();
        placement.foot_height = kAnkle;
        placement.settle = 0.1f;
        float off = 0, floats = 0, pressed = 0, through = 0, low = 10, high = 0, most = 0, last = 0, speed = 0;
        int stood = 0, in_rut = 0;
        for (int i = 0; i < 12 * kRate; ++i) {
            w.position.z += kSpeed * kStep;
            w.world.get<an::CapsuleMotion>(w.entity)->velocity = {0, 0, kSpeed};
            w.present();
            const float hips = w.hips_world().y, now = (hips - last) / kStep;
            if (i >= 2 * kRate) {
                low = std::min(low, hips);
                high = std::max(high, hips);
                most = std::max(most, std::abs(now - speed) / kStep);
                for (int side = 0; side < 2; ++side) {
                    const float phase = foot_phase(w.phase(), side);
                    const auto foot = w.foot_world(side);
                    const float over = foot.y - kAnkle - rut(foot.z);
                    const an::Quat turned = w.model()[static_cast<std::size_t>(w.rig.find(side == 0 ? "LeftFoot" : "RightFoot"))].r;
                    float gap = 1;
                    for (const float k : {-0.05f, 0.0f, 0.06f, 0.12f, 0.17f}) {
                        const an::Vec3 on = an::add(foot, an::qrotate(turned, {0, -kAnkle, k}));
                        gap = std::min(gap, on.y - rut(on.z));
                    }
                    through = std::max(through, -gap);
                    if (phase < 0.1f || phase > kStance - 0.1f) continue;
                    ++stood;
                    // a sole wholly on a rut's floor stands on it; one across an edge touches the ground somewhere, floats nowhere and goes through no wall
                    if (const float at = foot.z - std::round(foot.z / rut.every) * rut.every; at > 0.07f - rut.half && at < rut.half - 0.2f) { ++in_rut; off = std::max(off, std::abs(over)); }
                    floats = std::max(floats, gap);
                    pressed = std::max(pressed, -gap);
                }
            }
            last = hips;
            speed = now;
        }
        std::printf("    ruts %.2f m deep: %d of %d stances' frames in one, a standing foot %.4f m off its floor; across an edge a sole floats %.4f m and presses %.4f m in at most, %.4f m on its way; the hips move %.3f m, %.1f m/s2 at most\n", static_cast<double>(depth), in_rut, stood,
                    static_cast<double>(off), static_cast<double>(floats), static_cast<double>(pressed), static_cast<double>(through), static_cast<double>(high - low), static_cast<double>(most));
        JAGE_CHECK(in_rut > 20);
        if (depth <= 0.25f) JAGE_CHECK(off < 0.01f && floats < 0.02f && pressed < 0.03f);
    }
    // what comes back from the GPU after a teleport moves a standing foot without a step
    bool known = false;
    an::set_ground_relief([&known](jage::ecs::World&) -> an::GroundRelief {
        return [&known](double, double, float& ground, float& height) { ground = 0; height = -0.15f; return known; };
    });
    Walker w(WalkOptions{.idle = true, .stands = true});
    w.add<an::FootPlacement>().foot_height = kAnkle;
    for (int i = 0; i < 30; ++i) w.present();
    const float before = w.foot_world(0).y;
    known = true;
    float step = 0, foot = before;
    int frames = 0;
    for (int i = 0; i < 60; ++i) {
        w.present();
        const float y = w.foot_world(0).y;
        step = std::max(step, std::abs(y - foot));
        if (std::abs(y - foot) > 1e-4f) ++frames;
        foot = y;
    }
    std::printf("    a foot that learns of 0.15 m under it goes %.3f m down in %d frames, %.4f m in one at most\n", static_cast<double>(before - foot), frames, static_cast<double>(step));
    JAGE_CHECK(std::abs(before - foot - 0.15f) < 0.01f && step < 0.02f && frames >= 10);
    an::set_ground_relief({});
    an::set_ground_probe({});
}

// Bug: the relief was asked with a foot's place in the scene's frame, so in a Flat world the feet walked over ruts drawn elsewhere.
JAGE_TEST(locomotion, feet_find_the_worlds_ruts_wherever_the_origin_of_a_flat_world_stands) {
    constexpr float kSpeed = 1.1f;
    const Rut rut{.depth = 0.15f};
    an::set_ground_probe([](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
        hit = {from.x, 0, from.z};
        normal = {0, 1, 0};
        return std::abs(to.y - from.y) > std::abs(to.z - from.z) && from.y >= 0 && to.y <= 0;
    });
    for (const jage::core::Vec3d at : {jage::core::Vec3d{0, 0, 0}, jage::core::Vec3d{701000, 35, 399000}}) {
        an::set_ground_relief([rut, at](jage::ecs::World&) -> an::GroundRelief {
            return [rut, at](double, double z, float& ground, float& height) { ground = static_cast<float>(at.y); height = rut(static_cast<float>(z - at.z)); return true; };
        });
        Walker w(WalkOptions{.travel = true, .toes = 0.12f});
        sc::SceneOrigin& origin = *w.world.get<sc::SceneOrigin>(w.world.create<sc::SceneOrigin>());
        origin.space = sc::WorldSpace::Flat;
        origin.ecef = at;
        w.add<an::CapsuleMotion>();
        w.add<an::StrideWarp>();
        w.add<an::FootLock>();
        auto& placement = w.add<an::FootPlacement>();
        placement.foot_height = kAnkle;
        placement.settle = 0.1f;
        float off = 0;
        int in_rut = 0;
        for (int i = 0; i < 12 * kRate; ++i) {
            w.position.z += kSpeed * kStep;
            w.world.get<an::CapsuleMotion>(w.entity)->velocity = {0, 0, kSpeed};
            w.present();
            if (i < 2 * kRate) continue;
            for (int side = 0; side < 2; ++side) {
                const float phase = foot_phase(w.phase(), side);
                const auto foot = w.foot_world(side);
                const float along = foot.z - std::round(foot.z / rut.every) * rut.every;
                if (phase < 0.1f || phase > kStance - 0.1f || along < 0.07f - rut.half || along > rut.half - 0.2f) continue;
                ++in_rut;
                off = std::max(off, std::abs(foot.y - kAnkle - rut(foot.z)));
            }
        }
        std::printf("    the origin at %.0f, %.0f, %.0f: in %d frames a foot stands in a rut, %.4f m off its floor\n", at.x, at.y, at.z, in_rut, static_cast<double>(off));
        JAGE_CHECK(in_rut > 20 && off < 0.01f);
    }
    an::set_ground_relief({});
    an::set_ground_probe({});
}

// A slope is no flight: at a run up and down one the hips keep the height over the ground they have without `settle`.
JAGE_TEST(locomotion, the_hips_keep_their_height_over_a_slope_at_a_run) {
    constexpr float kSpeed = 5, kGrade = 0.32f;
    for (const float grade : {kGrade, -kGrade}) {
        an::set_ground_probe([grade](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
            hit = {from.x, grade * from.z, from.z};
            normal = an::normalize(an::Vec3{0, 1, -grade});
            return std::abs(to.y - from.y) > std::abs(to.z - from.z) && hit.y <= from.y && hit.y >= to.y;
        });
        float over[2]{};
        for (const int settles : {0, 1}) {
            Walker w(WalkOptions{.travel = true, .toes = 0.12f});
            w.add<an::CapsuleMotion>();
            auto& placement = w.add<an::FootPlacement>();
            placement.foot_height = kAnkle;
            placement.settle = settles == 1 ? 0.1f : 0.0f;
            for (int i = 0; i < 4 * kRate; ++i) {
                w.position.z += kSpeed * kStep;
                w.position.y = grade * w.position.z;
                w.world.get<an::CapsuleMotion>(w.entity)->velocity = {0, 0, kSpeed};
                w.present();
                if (i >= 2 * kRate) over[settles] += (w.hips_world().y - w.position.y) / (2 * kRate);
            }
        }
        std::printf("    %s: the hips %.3f m over the ground at once, %.3f m with settle 0.1\n", grade > 0 ? "up" : "down", static_cast<double>(over[0]), static_cast<double>(over[1]));
        JAGE_CHECK(std::abs(over[0] - over[1]) < 0.03f);
    }
    an::set_ground_probe({});
}

JAGE_TEST(locomotion, a_lift_takes_the_hips_along) {
    // one metre a second up, a floor with a step in it under one foot
    Walker w;
    auto& placement = w.add<an::FootPlacement>();
    placement.foot_height = kAnkle;
    placement.settle = 0.12f;
    float level = 0;
    an::set_ground_probe([&level](an::Vec3 from, an::Vec3, an::Vec3& hit, an::Vec3& normal) { hit = {from.x, level - (from.x > 0 ? 0.1f : 0.0f), from.z}; normal = {0, 1, 0}; return true; });
    float cycle[kRate]{}, differs = 0;
    for (int i = 0; i < 5 * kRate; ++i) {
        if (i >= 3 * kRate) level += kStep;
        w.position.y = level;
        w.present();
        const float over = w.hips_world().y - level;
        if (i >= 3 * kRate) differs = std::max(differs, std::abs(over - cycle[i % kRate]));
        cycle[i % kRate] = over;
    }
    an::set_ground_probe({});
    std::printf("    on a lift the hips go as on the floor within %.5f m\n", static_cast<double>(differs));
    JAGE_CHECK(differs < 0.001f);
}

// Treads the stride does not fit, up and down: no sole goes more than a centimetre into a riser, a tread carries at least a third of it, and a planted foot stands still.
JAGE_TEST(locomotion, a_sole_finds_its_place_between_the_risers_of_a_flight) {
    constexpr float kTread = 0.30f, kRiser = 0.17f, kSpeed = 2.13f * kTread / kCycle, kBall = 0.12f, kFront = 1.65f * kBall, kBack = 0.5f * kBall;
    for (const float way : {1.0f, -1.0f}) for (const std::uint32_t budget : {512u, 2u}) {
        const auto step_of = [](float z) { return std::floor(z / kTread); };
        const auto height = [way, step_of](float z) { return way * kRiser * step_of(z); };
        Walker w(WalkOptions{.travel = true, .toes = kBall});
        w.add<an::CapsuleMotion>();
        w.add<an::StrideWarp>();
        w.add<an::FootLock>();
        w.add<an::FootPlacement>().foot_height = kAnkle;
        an::Budget rays;
        rays.probes_per_frame = budget;
        an::set_budget(rays);
        an::set_ground_probe([height, step_of, way](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
            if (std::abs(to.y - from.y) > std::abs(to.z - from.z)) {
                hit = {from.x, height(from.z), from.z};
                normal = {0, 1, 0};
                return hit.y <= from.y && hit.y >= to.y;
            }
            const float dir = to.z > from.z ? 1.0f : -1.0f, edge = kTread * (step_of(from.z) + (dir > 0 ? 1.0f : 0.0f));
            hit = {from.x, from.y, edge};
            normal = {0, 0, -dir};
            return dir == way && (to.z - edge) * dir > 0 && from.y < height(edge + 0.5f * dir * kTread);
        });
        float jump = 0, sunk = 0, drift = 0, rests = 1, last[2]{}, planted_at[2]{};
        bool stood[2]{};
        for (int i = 0; i < 12 * kRate; ++i) {
            w.position.z += kSpeed * kStep;
            w.position.y = height(w.position.z);
            w.world.get<an::CapsuleMotion>(w.entity)->velocity = {0, 0, kSpeed};
            w.present();
            for (int side = 0; side < 2; ++side) {
                const float phase = foot_phase(w.phase(), side), clip = foot_target(w.phase(), side).y - kAnkle;
                const auto foot = w.foot_world(side);
                const float still = foot.y - clip, sole = foot.y - kAnkle;
                const bool stands = phase > 0.03f && phase < kStance - 0.03f;
                if (i >= kRate) {
                    jump = std::max(jump, std::abs(still - last[side]));
                    if (stands) {
                        sunk = std::max({sunk, height(foot.z + kFront - 0.01f) - sole, height(foot.z - kBack + 0.01f) - sole});
                        float on = 0;
                        for (int k = 0; k <= 20; ++k) on += std::abs(height(foot.z - kBack + (kFront + kBack) * static_cast<float>(k) / 20) - sole) < 0.005f ? 1.0f / 21 : 0.0f;
                        if (phase > 0.5f * kStance) rests = std::min(rests, on);
                        if (stood[side]) drift = std::max(drift, std::abs(foot.z - planted_at[side]));
                    }
                }
                if (stands && !stood[side]) planted_at[side] = foot.z;
                stood[side] = stands;
                last[side] = still;
            }
        }
        an::set_ground_probe({});
        an::set_budget({});
        std::printf("    %s, %u rays a frame: a sole %.4f m inside a riser, %.2f of it on a tread, a planted foot moves %.5f m, %.4f m a frame beside the clip\n", way > 0 ? "up" : "down", budget,
                    static_cast<double>(sunk), static_cast<double>(rests), static_cast<double>(drift), static_cast<double>(jump));
        JAGE_CHECK(drift < 0.002f);
        if (budget > 2) JAGE_CHECK(sunk < 0.01f && rests > 0.33f && jump < 0.046f);
    }
}

// From the level onto a flight, met at four phases of the gait, by a body that rises at the edge and by one that rises before it: no toe goes through a riser.
JAGE_TEST(locomotion, the_first_step_up_a_flight_clears_its_riser_at_every_phase) {
    constexpr float kTread = 0.30f, kRiser = 0.17f, kBall = 0.12f, kFront = 1.65f * kBall;
    const auto step_of = [](float z) { return std::max(0.0f, std::floor(z / kTread) + 1); };  // the first riser at 0
    const auto height = [step_of](float z) { return kRiser * step_of(z); };
    // a tread a step, and a tread and a half
    for (const float speed : {0.6f, 0.9f}) for (const float early : {0.0f, 0.2f}) for (int quarter = 0; quarter < 4; ++quarter) {
        Walker w(WalkOptions{.travel = true, .toes = kBall});
        w.add<an::CapsuleMotion>();
        w.add<an::StrideWarp>();
        w.add<an::FootLock>();
        w.add<an::FootPlacement>().foot_height = kAnkle;
        an::set_ground_probe([height, step_of](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
            if (std::abs(to.y - from.y) > std::abs(to.z - from.z)) {
                hit = {from.x, height(from.z), from.z};
                normal = {0, 1, 0};
                return hit.y <= from.y && hit.y >= to.y;
            }
            const float edge = kTread * step_of(from.z);
            hit = {from.x, from.y, edge};
            normal = {0, 0, -1};
            return to.z > edge && from.y < height(edge + 0.01f);
        });
        w.position.z = -2 * speed * kCycle + 0.25f * static_cast<float>(quarter) * speed * kCycle;
        float into = 0, sunk = 0, at = 0;
        for (int i = 0; i < 4 * kRate; ++i) {
            w.position.z += speed * kStep;
            w.position.y = height(w.position.z + early);
            w.world.get<an::CapsuleMotion>(w.entity)->velocity = {0, 0, speed};
            w.present();
            if (i < kRate / 2) continue;
            for (int side = 0; side < 2; ++side) {
                const auto foot = w.foot_world(side);
                const float sole = foot.y - kAnkle, tip = foot.z + kFront, edge = kTread * step_of(foot.z);
                sunk = std::max(sunk, height(foot.z) - sole);
                if (tip > edge && sole < height(edge + 0.01f) - 0.005f && tip - edge > into) { into = tip - edge; at = edge; }
            }
        }
        an::set_ground_probe({});
        std::printf("    %.1f m/s, phase %d/4, body %.1f m early: a toe at most %.4f m behind a riser (at %.1f m), an ankle %.4f m into a tread\n", static_cast<double>(speed), quarter, static_cast<double>(early), static_cast<double>(into), static_cast<double>(at), static_cast<double>(sunk));
        JAGE_CHECK(into < 0.01f && sunk < 0.02f);
    }
}

// The body stalls against a riser and the clip draws the foot that came down back over the edge: it stays on its tread while its tip is over it.
JAGE_TEST(locomotion, a_foot_drawn_back_to_the_edge_of_its_tread_stays_on_it) {
    constexpr float kRiser = 0.17f, kBall = 0.12f, kFront = 1.65f * kBall;
    auto rig = biped();
    rig.names.push_back("LeftToes");
    rig.parents.push_back(rig.find("LeftFoot"));
    rig.rest.push_back({{0, 0.02f - kAnkle, kBall}, {}, {1, 1, 1}});
    const int feet[] = {rig.find("LeftFoot")}, toes = rig.find("LeftToes"), hips = rig.find("Hips");
    const an::Sole soles[] = {{toes, kFront, 0.5f * kBall}};
    const auto flight = [](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
        hit = {from.x, from.z >= 0 ? kRiser : 0.0f, from.z};
        normal = {0, 1, 0};
        return hit.y <= from.y && hit.y >= to.y;
    };
    an::GroundState ground;
    an::GroundRig with{};
    with.state = &ground;
    with.dt = kStep;
    with.ahead = 8;
    with.soles = soles;
    an::FootSettings settings;
    settings.foot_height = kAnkle;
    float lowest = 1, off = 1;
    for (int k = 0; k <= 30; ++k) {
        const float z = 0.05f - 0.01f * static_cast<float>(k);
        an::PoseSpace ps{&rig, rig.rest, {}};
        ps.build();
        const an::Quat flat{};
        an::two_bone_ik(ps, feet[0], {0.1f, kAnkle, z}, &flat, {0, 0, 1}, 1);
        (void)an::foot_placement(ps, hips, feet, {}, flight, settings, 8, {}, {}, with);
        const float sole = ps.model[static_cast<std::size_t>(feet[0])].t.y - kAnkle;
        if (z + 0.9f * kFront > 0) lowest = std::min(lowest, sole);
        off = sole;
    }
    std::printf("    the sole %.4f m high at the lowest while its tip is over the tread, %.4f m high past the edge\n", static_cast<double>(lowest), static_cast<double>(off));
    JAGE_CHECK(lowest > kRiser - 0.002f && off < 0.03f);
}

// Going down, the ball stands past the edge of a tread: as the heel comes up the boot leaves over the edge, not through it.
JAGE_TEST(locomotion, a_foot_that_leaves_a_tread_keeps_it_until_its_heel_is_past_the_edge) {
    constexpr float kRiser = 0.17f, kBall = 0.12f, kFront = 1.65f * kBall, kBack = 0.5f * kBall;
    auto rig = biped();
    rig.names.push_back("LeftToes");
    rig.parents.push_back(rig.find("LeftFoot"));
    rig.rest.push_back({{0, 0.02f - kAnkle, kBall}, {}, {1, 1, 1}});
    const int feet[] = {rig.find("LeftFoot")}, toes = rig.find("LeftToes"), hips = rig.find("Hips");
    const an::Sole soles[] = {{toes, kFront, kBack}};
    const auto flight = [](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
        hit = {from.x, from.z <= 0 ? kRiser : 0.0f, from.z};
        normal = {0, 1, 0};
        return hit.y <= from.y && hit.y >= to.y;
    };
    an::GroundState ground;
    an::GroundRig with{};
    with.state = &ground;
    with.dt = kStep;
    with.ahead = 8;
    with.soles = soles;
    an::FootSettings settings;
    settings.foot_height = kAnkle;
    float deepest = 0, off = 1;
    for (int k = 0; k <= 60; ++k) {
        const float gone = std::max(0.0f, static_cast<float>(k - 10)), lift = std::min(0.08f, 0.006f * gone), z = -0.04f + 0.006f * gone;
        an::PoseSpace ps{&rig, rig.rest, {}};
        ps.build();
        const an::Quat flat{};
        an::two_bone_ik(ps, feet[0], {0.1f, kAnkle + lift, z}, &flat, {0, 0, 1}, 1);
        (void)an::foot_placement(ps, hips, feet, {}, flight, settings, 8, {}, {}, with);
        const float sole = ps.model[static_cast<std::size_t>(feet[0])].t.y - kAnkle;
        if (z - 0.9f * kBack < 0) deepest = std::max(deepest, kRiser + lift - sole);
        off = sole - lift;
    }
    std::printf("    the sole at most %.4f m below its way over the tread, %.4f m above the lower one in the end\n", static_cast<double>(deepest), static_cast<double>(off));
    JAGE_CHECK(deepest < 0.002f && off < 0.005f);
}

// A foot that hangs still at the end of its swing is given another tread by the point that carries it: it goes there, it does not jump.
JAGE_TEST(locomotion, a_still_foot_eases_down_when_its_carrying_point_passes_an_edge) {
    constexpr float kRiser = 0.17f, kEdge = 0.05f;
    const auto rig = biped();
    const int feet[] = {rig.find("LeftFoot")}, hips = rig.find("Hips");
    const auto flight = [](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
        hit = {from.x, from.z <= kEdge ? kRiser : 0.0f, from.z};
        normal = {0, 1, 0};
        return hit.y <= from.y && hit.y >= to.y;
    };
    an::GroundState ground;
    an::GroundRig with{};
    with.state = &ground;
    with.dt = kStep;
    an::FootSettings settings;
    settings.foot_height = kAnkle;
    float last = 0, jump = 0;
    for (int k = 0; k <= 40; ++k) {
        an::PoseSpace ps{&rig, rig.rest, {}};
        ps.build();
        const an::Quat flat{};
        an::two_bone_ik(ps, feet[0], {0.1f, kAnkle + 0.02f, 0}, &flat, {0, 0, 1}, 1);
        if (k == 10) { ground.steps[0].along = {0, 0, 1}; ground.steps[0].on = 0.06f; }
        (void)an::foot_placement(ps, hips, feet, {}, flight, settings, 8, {}, {}, with);
        const float sole = ps.model[static_cast<std::size_t>(feet[0])].t.y - kAnkle - 0.02f;
        if (k > 0) jump = std::max(jump, std::abs(sole - last));
        last = sole;
    }
    std::printf("    at most %.4f m a frame, %.4f m above the lower tread in the end\n", static_cast<double>(jump), static_cast<double>(last));
    JAGE_CHECK(jump < 0.04f && std::abs(last) < 0.002f);
}

JAGE_TEST(locomotion, the_unprobed_foot_keeps_its_lock_when_the_other_tread_lowers_the_hips) {
    Walker w;
    w.add<an::FootLock>();
    w.add<an::FootPlacement>().foot_height = kAnkle;
    an::Budget budget;
    budget.probes_per_frame = 1;
    an::set_budget(budget);
    int probes = 0;
    an::set_ground_probe([&probes](an::Vec3 from, an::Vec3, an::Vec3& hit, an::Vec3& normal) {
        ++probes;
        hit = {from.x, -0.07f, from.z};
        normal = {0, 1, 0};
        return true;
    });
    w.step({0, 0, kClipSpeed});
    an::set_ground_probe({});
    an::set_budget({});
    JAGE_CHECK(probes == 1);
    JAGE_CHECK(std::abs(w.foot_world(0).y - (kAnkle - 0.07f)) < 0.002f);
    JAGE_CHECK(std::abs(w.foot_world(1).y - kAnkle) < 0.002f);
}

JAGE_TEST(locomotion, foot_placement_follows_the_bend_plane_of_a_rolled_shin) {
    const auto rig = biped();
    an::PoseSpace ps{&rig, rig.rest, {}};
    ps.build();
    const int foot = rig.find("LeftFoot");
    an::two_bone_ik(ps, foot, {0.1f, kAnkle, 0}, nullptr, {0, 0, 1}, 1);
    const auto knee = static_cast<std::size_t>(rig.find("LeftLowerLeg"));
    ps.local[knee].r = an::qmul(ps.local[knee].r, an::qaxis_angle({0, 1, 0}, 1.57079633f));
    ps.build();
    const int feet[] = {foot};
    const auto tread = [](an::Vec3 from, an::Vec3, an::Vec3& hit, an::Vec3& normal) {
        hit = {from.x, 0.12f, from.z};
        normal = {0, 1, 0};
        return true;
    };
    JAGE_CHECK(an::foot_placement(ps, rig.find("Hips"), feet, {}, tread, {}, 1) == 1);
    const auto ankle = ps.model[static_cast<std::size_t>(foot)].t;
    JAGE_CHECK(an::length(an::sub(ankle, {0.1f, kAnkle + 0.12f, 0})) < 0.002f);
    JAGE_CHECK(std::abs(ps.model[knee].t.x - 0.1f) < 0.002f && ps.model[knee].t.z > 0);
}

// The farthest a planted foot leaves the place of its plant, over `cycles`; the frames of a plant and a lift are left out.
float stance_drift(Walker& w, an::Vec3 velocity, int cycles) {
    float worst = 0;
    an::Vec3 anchor[2]{};
    bool held[2] = {false, false};
    for (int k = 0; k < cycles * kRate; ++k) {
        w.step(velocity);
        for (int side = 0; side < 2; ++side) {
            const float p = foot_phase(w.phase(), side);
            const bool inside = p > 0.02f && p < kStance - 0.02f;
            const an::Vec3 f = w.foot_world(side);
            if (inside && !held[side]) anchor[side] = f;
            if (inside) worst = std::max(worst, an::length(an::sub(f, anchor[side])));
            held[side] = inside;
        }
    }
    return worst;
}

}  // namespace

// A clip at 0.5, 1 and 1.5 times its speed keeps its stance feet in place: the stride follows the capsule.
JAGE_TEST(locomotion, stride_warp_keeps_stance_feet_within_a_centimetre_at_half_full_and_one_and_a_half_speed) {
    float hips[3] = {0, 0, 0};
    int at = 0;
    for (const float factor : {0.5f, 1.0f, 1.5f}) {
        const an::Vec3 velocity{0, 0, kClipSpeed * factor};
        Walker plain;
        plain.add<an::CapsuleMotion>().animation_velocity = {0, 0, kClipSpeed};
        const float sliding = stance_drift(plain, velocity, 2);
        Walker warped;
        warped.add<an::CapsuleMotion>().animation_velocity = {0, 0, kClipSpeed};
        (void)warped.add<an::StrideWarp>();
        const float drift = stance_drift(warped, velocity, 2);
        float lowest = 1e9f;
        for (int k = 0; k < kRate; ++k) { warped.step(velocity); lowest = std::min(lowest, warped.model()[1].t.y); }
        hips[at++] = lowest;
        std::printf("    %.1f times the clip's %.3f m/s: stance drift %.4f m warped, %.4f m without; hips down to %.3f m\n", static_cast<double>(factor), static_cast<double>(kClipSpeed), static_cast<double>(drift), static_cast<double>(sliding), static_cast<double>(lowest));
        JAGE_CHECK(drift < 0.01f);
        if (factor != 1.0f) JAGE_CHECK(sliding > 0.1f);
    }
    // the longer stride lowers the pelvis, within the component's limit; the shorter one leaves it
    JAGE_CHECK(hips[2] < hips[1] - 0.02f && hips[2] > hips[1] - 0.15f - 1e-4f);
    JAGE_CHECK(std::fabs(hips[0] - hips[1]) < 1e-4f);
}

// Steps of half the length lift and lower the hips by about a quarter; at the clip's own speed they go as the clip has them.
JAGE_TEST(locomotion, short_steps_sway_the_hips_less) {
    float sways[2]{};
    for (const int half : {0, 1}) {
        Walker w(WalkOptions{.bob = 0.03f});
        w.add<an::CapsuleMotion>().animation_velocity = {0, 0, kClipSpeed};
        (void)w.add<an::StrideWarp>();
        float low = 10, high = 0;
        for (int k = 0; k < 4 * kRate; ++k) {
            w.step({0, 0, kClipSpeed * (half == 1 ? 0.5f : 1.0f)});
            if (k < 2 * kRate) continue;
            low = std::min(low, w.model()[1].t.y);
            high = std::max(high, w.model()[1].t.y);
        }
        sways[half] = high - low;
    }
    std::printf("    the hips sway by %.4f m at the clip's speed and %.4f m at half of it\n", static_cast<double>(sways[0]), static_cast<double>(sways[1]));
    JAGE_CHECK(std::abs(sways[0] - 0.06f) < 0.002f && sways[1] > 0.008f && sways[1] < 0.024f);
}

// Beyond the largest ratio the stride stays at it: the playback rate has to carry the rest.
// The end of a climb: the front foot stands, the other one trails half a metre high. A few per cent of stride move no hips.
JAGE_TEST(locomotion, a_trailing_foot_in_the_air_does_not_pull_the_hips_down) {
    const auto rig = biped();
    const int feet[] = {rig.find("LeftFoot"), rig.find("RightFoot")}, hips = rig.find("Hips");
    const an::Quat flat{};
    const auto drop = [&](float height, float behind) {
        an::PoseSpace ps{&rig, rig.rest, {}};
        ps.build();
        an::two_bone_ik(ps, feet[0], {0.1f, kAnkle, 0.1f}, &flat, {0, 0, 1}, 1);
        an::two_bone_ik(ps, feet[1], {-0.1f, height, -behind}, &flat, {0, 0, 1}, 1);
        const auto trailing = ps.model[static_cast<std::size_t>(feet[1])].t;
        const float sunk = an::stride_warp(ps, hips, feet, {0, 0, 1}, 1.04f, 0.15f);
        JAGE_CHECK(std::abs(ps.model[static_cast<std::size_t>(feet[0])].t.z - 0.104f) < 0.002f);
        std::printf("    trailing foot %.2f m high, %.2f m behind: the hips sink %.4f m\n", static_cast<double>(trailing.y), static_cast<double>(-trailing.z), static_cast<double>(sunk));
        return sunk;
    };
    JAGE_CHECK(drop(0.45f, 0.7f) < 0.005f);
    JAGE_CHECK(drop(kAnkle, 0.35f) > 0.004f);
}

JAGE_TEST(locomotion, stride_warp_stops_at_its_largest_ratio) {
    Walker w;
    w.add<an::CapsuleMotion>().animation_velocity = {0, 0, kClipSpeed};
    w.add<an::StrideWarp>().max_ratio = 1.2f;
    float reach = 0;
    for (int k = 0; k < kRate; ++k) { w.step({0, 0, kClipSpeed * 2}); reach = std::max(reach, w.model()[static_cast<std::size_t>(w.rig.find("LeftFoot"))].t.z); }
    std::printf("    the left foot reaches %.4f m ahead at ratio 1.2 (the clip: %.3f m)\n", static_cast<double>(reach), static_cast<double>(kHalfStride));
    JAGE_CHECK(std::fabs(reach - kHalfStride * 1.2f) < 0.005f);
}

// A 45 and a 90 degree strafe on the forward clip: the feet run along the movement line and the chest keeps the facing.
JAGE_TEST(locomotion, orientation_warp_keeps_the_feet_on_the_movement_line_at_45_and_90_degrees) {
    for (const float degrees : {45.0f, 90.0f, -90.0f}) {
        const float rad = degrees * 3.14159265f / 180.0f;
        const an::Vec3 along{std::sin(rad), 0, std::cos(rad)};
        const an::Vec3 across{std::cos(rad), 0, -std::sin(rad)};
        Walker w;
        w.add<an::CapsuleMotion>().animation_velocity = {0, 0, kClipSpeed};
        w.add<an::OrientationWarp>().rate = 0;
        (void)w.add<an::StrideWarp>();
        const float drift = stance_drift(w, an::mul(along, kClipSpeed), 2);
        // each foot keeps its distance from the line through the capsule along the movement
        float lo[2] = {1e9f, 1e9f}, hi[2] = {-1e9f, -1e9f}, chest_off = 0, hips_off = 0;
        for (int k = 0; k < kRate; ++k) {
            w.step(an::mul(along, kClipSpeed));
            const an::Pose m = w.model();
            for (int side = 0; side < 2; ++side) {
                const float d = an::dot(m[static_cast<std::size_t>(w.rig.find(side == 0 ? "LeftFoot" : "RightFoot"))].t, across);
                lo[side] = std::min(lo[side], d);
                hi[side] = std::max(hi[side], d);
            }
            chest_off = std::max(chest_off, an::length(an::sub(an::qrotate(m[3].r, {0, 0, 1}), an::Vec3{0, 0, 1})));
            hips_off = std::max(hips_off, an::length(an::sub(an::qrotate(m[1].r, {0, 0, 1}), along)));
        }
        const float spread = std::max(hi[0] - lo[0], hi[1] - lo[1]);
        std::printf("    %.0f degrees: stance drift %.4f m, the feet leave their line by %.4f m, chest off the facing %.5f, hips off the movement %.5f\n", static_cast<double>(degrees), static_cast<double>(drift), static_cast<double>(spread), static_cast<double>(chest_off), static_cast<double>(hips_off));
        JAGE_CHECK(drift < 0.01f);
        JAGE_CHECK(spread < 0.01f);
        JAGE_CHECK(chest_off < 1e-3f && hips_off < 1e-3f);
        // the left foot stays on the left of the movement line
        JAGE_CHECK(lo[0] > 0.09f && hi[1] < -0.09f);
    }
}

// The warps read a clip's travel in the body's frame, however the rig's root bone rests.
JAGE_TEST(locomotion, the_warps_do_the_same_on_a_rig_whose_root_bone_rests_turned) {
    const auto walked = [](an::Quat rest) {
        WalkOptions o;
        o.travel = true;
        o.rest = rest;
        Walker w(o);
        w.add<an::CapsuleMotion>();
        w.add<an::OrientationWarp>();
        w.add<an::StrideWarp>();
        std::vector<an::Vec3> places;
        for (int k = 0; k < 90; ++k) {
            w.step(k < 45 ? an::Vec3{0.8f * kClipSpeed, 0, 0.8f * kClipSpeed} : an::Vec3{0, 0, 1.3f * kClipSpeed});
            const an::Pose m = w.model();
            for (std::size_t b = 1; b < m.size(); ++b) places.push_back(m[b].t);
        }
        return places;
    };
    const auto even = walked({});
    for (const an::Vec3 axis : {an::Vec3{1, 0, 0}, an::Vec3{0, 1, 0}, an::Vec3{0, 0, 1}})
        for (const float rest : {-90.0f, 90.0f}) {
            const auto turned = walked(an::qaxis_angle(axis, rest * 0.01745329252f));
            float off = 0;
            for (std::size_t i = 0; i < even.size(); ++i) off = std::max(off, an::length(an::sub(even[i], turned[i])));
            std::printf("    a root resting %.0f degrees about (%.0f %.0f %.0f): the pose is %.5f m off an even root's\n", static_cast<double>(rest), static_cast<double>(axis.x),
                        static_cast<double>(axis.y), static_cast<double>(axis.z), static_cast<double>(off));
            JAGE_CHECK(turned.size() == even.size() && off < 0.001f);
        }
}

// The turn stops at max_degrees and follows a new direction at `rate` degrees per second.
JAGE_TEST(locomotion, orientation_warp_clamps_its_turn_and_follows_at_its_rate) {
    Walker w;
    w.add<an::CapsuleMotion>().animation_velocity = {0, 0, kClipSpeed};
    an::OrientationWarp& o = w.add<an::OrientationWarp>();
    o.max_degrees = 30;
    o.rate = 90;
    auto hips_yaw = [&] { const an::Vec3 f = an::qrotate(w.model()[1].r, {0, 0, 1}); return std::atan2(f.x, f.z) * 180.0f / 3.14159265f; };
    w.step({0, 0, kClipSpeed});
    JAGE_CHECK(std::fabs(hips_yaw()) < 0.01f);
    for (int k = 0; k < 10; ++k) w.step({kClipSpeed, 0, 0});
    const float after_ten = hips_yaw();
    for (int k = 0; k < 60; ++k) w.step({kClipSpeed, 0, 0});
    std::printf("    hips turned %.2f degrees after ten frames at 90 degrees per second, %.2f at rest (limit 30)\n", static_cast<double>(after_ten), static_cast<double>(hips_yaw()));
    JAGE_CHECK(std::fabs(after_ten - 15.0f) < 0.1f);
    JAGE_CHECK(std::fabs(hips_yaw() - 30.0f) < 0.05f);
    // a capsule that stands still turns the lower body back
    for (int k = 0; k < 60; ++k) w.step({0, 0, 0});
    JAGE_CHECK(std::fabs(hips_yaw()) < 0.01f);
}

// A planted foot stays where it was planted while the capsule lags the clip, by contact curves and by markers alike,
// and returns to the animation within blend_out without a jump.
JAGE_TEST(locomotion, foot_lock_holds_a_planted_foot_and_lets_it_go_over_blend_out) {
    for (const an::FootContactSource source : {an::FootContactSource::Curves, an::FootContactSource::Markers}) {
        const an::Vec3 velocity{0, 0, kClipSpeed * 0.7f};
        Walker free_walker;
        const float sliding = stance_drift(free_walker, velocity, 2);
        Walker w;
        an::FootLock& lock = w.add<an::FootLock>();
        lock.source = source;
        const float drift = stance_drift(w, velocity, 2);
        if (source == an::FootContactSource::Curves) JAGE_CHECK(w.world.get<an::FootLock>(w.entity)->left_contact + w.world.get<an::FootLock>(w.entity)->right_contact >= 1.0f);
        // the left foot from its lift on: the distance to the animated foot of an unlocked twin shrinks to nothing within blend_out
        Walker twin(WalkOptions{}, false);
        for (int k = 0; k < w.steps; ++k) twin.step(velocity);
        float gap_at_lift = 0, gap_after = 1, largest_step = 0, previous_gap = 0;
        int since_lift = -1;
        for (int k = 0; k < kRate; ++k) {
            w.step(velocity);
            twin.step(velocity);
            const float gap = an::length(an::sub(w.foot_world(0), twin.foot_world(0)));
            const bool down = planted(w.phase(), 0);
            if (!down && since_lift < 0) { since_lift = 0; gap_at_lift = previous_gap; }
            else if (!down && since_lift >= 0) {
                ++since_lift;
                largest_step = std::max(largest_step, std::fabs(gap - previous_gap));
                if (since_lift == static_cast<int>(0.15f * static_cast<float>(kRate)) + 1) gap_after = gap;
            } else since_lift = -1;
            previous_gap = gap;
        }
        std::printf("    %s: stance drift %.5f m locked, %.4f m without; %.4f m from the animation at the lift, %.5f m after blend_out, %.4f m the largest frame\n", source == an::FootContactSource::Curves ? "curves" : "markers", static_cast<double>(drift), static_cast<double>(sliding), static_cast<double>(gap_at_lift), static_cast<double>(gap_after), static_cast<double>(largest_step));
        JAGE_CHECK(sliding > 0.05f);
        JAGE_CHECK(drift < 0.001f);
        JAGE_CHECK(gap_at_lift > 0.05f && gap_after < 1e-4f);
        JAGE_CHECK(largest_step < gap_at_lift * 0.5f);
    }
}

// Between the heel's lift and the toes' the foot turns over its toes: they stand still in the world while the capsule lags the clip.
JAGE_TEST(locomotion, a_foot_rolls_over_toes_that_stand_until_they_leave_the_ground) {
    constexpr float kRoll = 0.12f;
    const an::Vec3 velocity{0, 0, kClipSpeed * 0.7f};
    for (const bool ground : {false, true}) {
        const WalkOptions o{.toes = 0.12f, .roll = kRoll};
        Walker w(o);
        w.add<an::FootLock>();
        if (ground) {
            w.add<an::FootPlacement>().foot_height = kAnkle;
            an::set_ground_probe([](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
                if (from.y < 0 || to.y > 0) return false;
                hit = {from.x, 0, from.z};
                normal = {0, 1, 0};
                return true;
            });
        }
        Walker twin(o, false);
        const auto toes = [](const Walker& a) { return an::add(a.position, a.model()[static_cast<std::size_t>(a.rig.find("LeftToes"))].t); };
        an::Vec3 stood{};
        float drift = 0, sliding = 0, frame = 0, left = 1, previous = 0, before = 0;
        for (int k = 0; k < 3 * kRate; ++k) {
            w.step(velocity);
            twin.step(velocity);
            const float phase = foot_phase(w.phase(), 0);
            const an::Vec3 at = toes(w);
            const float gap = an::length(an::sub(w.foot_world(0), twin.foot_world(0)));
            if (k > kRate) {
                if (phase > kStance - 0.05f && phase < kStance - 0.02f) { stood = at; before = toes(twin).z; }
                else if (phase >= kStance - 0.02f && phase < kStance + kRoll - 0.01f) {
                    drift = std::max(drift, std::hypot(at.x - stood.x, at.z - stood.z));
                    sliding = std::max(sliding, std::fabs(toes(twin).z - before));
                }
                if (phase >= kStance) frame = std::max(frame, std::fabs(gap - previous));
                if (phase > kStance + kRoll + 0.2f && phase < 0.98f) left = std::min(left, gap);
            }
            previous = gap;
        }
        an::set_ground_probe({});
        std::printf("    %s: the toes move %.4f m from the last of the stance to their lift, %.4f m in the clip; %.4f m the largest frame against the clip, %.5f m left after the fade\n", ground ? "on the ground" : "without placement", static_cast<double>(drift), static_cast<double>(sliding), static_cast<double>(frame), static_cast<double>(left));
        JAGE_CHECK(sliding > 0.02f);
        JAGE_CHECK(drift < 0.002f);
        JAGE_CHECK(frame < 0.03f);
        JAGE_CHECK(left < 1e-4f);
    }
}

// A capsule that jumps away breaks the lock instead of stretching the leg after it; the next plant locks again.
JAGE_TEST(locomotion, foot_lock_breaks_beyond_max_distance_and_arms_at_the_next_plant) {
    Walker w;
    Walker twin(WalkOptions{}, false);
    (void)w.add<an::FootLock>();
    const an::Vec3 velocity{0, 0, kClipSpeed};
    for (int k = 0; k < 10; ++k) { w.step(velocity); twin.step(velocity); }
    JAGE_CHECK(planted(w.phase(), 0));
    w.position.z += 2;
    twin.position.z += 2;
    w.step(velocity);
    twin.step(velocity);
    const float at_jump = an::length(an::sub(w.foot_world(0), twin.foot_world(0)));
    for (int k = 0; k < 11; ++k) { w.step(velocity); twin.step(velocity); }
    JAGE_CHECK(planted(w.phase(), 0));
    const float gap = an::length(an::sub(w.foot_world(0), twin.foot_world(0)));
    std::printf("    a 2 m jump leaves the planted foot %.4f m from the animation in its frame (max_distance 0.35), %.5f m 0.2 s after it\n", static_cast<double>(at_jump), static_cast<double>(gap));
    JAGE_CHECK(at_jump < 0.35f);
    JAGE_CHECK(gap < 1e-4f);
    // the next stance of that foot holds again
    for (int k = 0; k < kRate; ++k) w.step(velocity);
    JAGE_CHECK(stance_drift(w, an::mul(velocity, 0.7f), 1) < 0.001f);
}

// Foot lock and foot placement together, the capsule on the ground it walks: the locked foot keeps its place over the
// ground and stands on the slope, downhill and uphill.
JAGE_TEST(locomotion, a_locked_foot_keeps_its_place_under_foot_placement_on_a_slope) {
    for (const float slope : {-0.05f, 0.05f}) {
        Walker w;
        (void)w.add<an::FootLock>();
        an::FootPlacement& fp = w.add<an::FootPlacement>();
        fp.foot_height = kAnkle;
        an::set_ground_probe([slope](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
            const float ground = slope * from.z;
            if (from.y < ground || to.y > ground) return false;
            hit = {from.x, ground, from.z};
            normal = an::normalize(an::Vec3{0, 1, -slope});
            return true;
        });
        const an::Vec3 velocity{0, slope * kClipSpeed * 0.7f, kClipSpeed * 0.7f};
        float flat = 0, off_ground = 0;
        an::Vec3 anchor[2]{};
        bool held[2] = {false, false};
        for (int k = 0; k < 2 * kRate; ++k) {
            w.step(velocity);
            for (int side = 0; side < 2; ++side) {
                const float p = foot_phase(w.phase(), side);
                const bool inside = p > 0.02f && p < kStance - 0.02f;
                const an::Vec3 f = w.foot_world(side);
                if (inside && !held[side]) anchor[side] = f;
                if (inside) {
                    flat = std::max(flat, std::hypot(f.x - anchor[side].x, f.z - anchor[side].z));
                    off_ground = std::max(off_ground, std::fabs(f.y - (slope * f.z + kAnkle)));
                }
                held[side] = inside;
            }
        }
        an::set_ground_probe({});
        std::printf("    %+.0f cm per metre, the capsule %.2f m %s: a locked foot moves %.5f m over the ground and stands %.5f m off its height\n", static_cast<double>(slope * 100), static_cast<double>(std::fabs(w.position.y)), slope < 0 ? "down" : "up", static_cast<double>(flat), static_cast<double>(off_ground));
        JAGE_CHECK(std::fabs(w.position.y) > 0.05f);
        JAGE_CHECK(flat < 0.002f);
        JAGE_CHECK(off_ground < 0.002f);
    }
}

// A contact that begins and ends with the ankle 20 mm up: the lock takes the lift out and gives it back over its blend.
JAGE_TEST(locomotion, a_lifted_heel_strike_and_toe_off_meet_the_lock_without_a_step) {
    Walker w(WalkOptions{.toe_lift = 0.02f});
    w.add<an::FootLock>().blend_out = 0.3f;
    w.add<an::FootPlacement>().foot_height = kAnkle;
    Walker clip(WalkOptions{.toe_lift = 0.02f}, false);
    clip.add<an::FootPlacement>().foot_height = kAnkle;
    float step = 0, held = 0, previous[2]{};
    for (int k = 0; k < 2 * kRate; ++k) {
        w.step({0, 0, kClipSpeed});
        clip.step({0, 0, kClipSpeed});
        for (int side = 0; side < 2; ++side) {
            const float gap = w.foot_world(side).y - clip.foot_world(side).y;
            if (k > 0) step = std::max(step, std::fabs(gap - previous[side]));
            held = std::min(held, gap);
            previous[side] = gap;
        }
    }
    std::printf("    a 20 mm toe-off and heel strike: the lock holds the ankle down by up to %.4f m and moves it by at most %.4f m a frame against the clip\n", static_cast<double>(-held), static_cast<double>(step));
    JAGE_CHECK(held < -0.015f);
    JAGE_CHECK(step < 0.002f);
}

// A locked foot the probe budget skips stands on its last support, and the hips drop for it as on a probed frame.
JAGE_TEST(locomotion, a_locked_foot_the_probe_budget_skips_keeps_its_last_support) {
    constexpr float slope = -0.05f;
    an::set_ground_probe([](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
        const float ground = slope * from.z;
        if (from.y < ground || to.y > ground) return false;
        hit = {from.x, ground, from.z};
        normal = an::normalize(an::Vec3{0, 1, -slope});
        return true;
    });
    Walker skipped;
    skipped.add<an::FootLock>();
    skipped.add<an::FootPlacement>().foot_height = kAnkle;
    Walker probed(WalkOptions{}, false);
    probed.add<an::FootLock>();
    probed.add<an::FootPlacement>().foot_height = kAnkle;
    an::Budget one;
    one.probes_per_frame = 1;
    const an::Vec3 velocity{0, slope * kClipSpeed, kClipSpeed};
    const int hips = skipped.rig.find("Hips"), right = skipped.rig.find("RightFoot");
    float foot = 0, pelvis = 0;
    for (int k = 0; k < 2 * kRate; ++k) {
        if (k % 2) an::set_budget(one);
        skipped.step(velocity);
        an::set_budget({});
        probed.step(velocity);
        if (k % 2 == 0) continue;
        const an::Pose a = skipped.model(), b = probed.model();
        foot = std::max(foot, std::fabs(a[static_cast<std::size_t>(right)].t.y - b[static_cast<std::size_t>(right)].t.y));
        pelvis = std::max(pelvis, std::fabs(a[static_cast<std::size_t>(hips)].t.y - b[static_cast<std::size_t>(hips)].t.y));
    }
    an::set_ground_probe({});
    std::printf("    every second frame one probe for two feet: the skipped foot stands within %.4f m and the hips within %.4f m of a probed walk\n", static_cast<double>(foot), static_cast<double>(pelvis));
    JAGE_CHECK(foot < 0.002f);
    JAGE_CHECK(pelvis < 0.002f);
}

namespace ph = jage::physics;

// A box whose local origin is the centre of its top.
ecs::Entity floor_box(ecs::World& world, float height, bool moves) {
    ph::link_physics_components();
    const auto box = world.create<sc::Transform, ph::Collider>();
    world.get<sc::Transform>(box)->position.y = height;
    world.get<sc::LocalToWorld>(box)->value = sc::Mat4::translation(0, height, 0);
    auto& shape = *world.get<ph::Collider>(box);
    shape.size = {8, 0.1f, 8};
    shape.center.y = -0.05f;
    if (moves) {
        world.add(box, ecs::type_id<ph::RigidBody>());
        world.get<ph::RigidBody>(box)->motion = ph::MotionType::Kinematic;
    }
    return box;
}

void show_at(ecs::World& world, ecs::Entity e, an::Vec3 at, an::Quat turn) {
    auto& t = *world.get<sc::Transform>(e);
    t.position = at;
    t.rotation = turn;
    world.get<sc::LocalToWorld>(e)->value = sc::Mat4::translation(at.x, at.y, at.z) * sc::Mat4::rotation(turn);
}

JAGE_TEST(locomotion, a_release_a_step_and_a_spring_keep_game_time) {
    namespace sim = jage::sim;
    struct Sample { float reach, lift, spring; };
    const auto run = [](int frames, bool release, bool menu) {
        Walker w(WalkOptions{.curves = false, .markers = false, .idle = true});
        an::Avatar avatar;
        avatar.skeleton = w.rig;
        avatar.skeleton.rest[3].t.x = 0.1f;
        an::register_avatar(kAvatar, avatar);
        an::SpringChain chain;
        chain.root = jage::schema::intern("Spine");
        chain.gravity = 10;
        chain.stiffness = chain.damping = 0.05f;
        w.add<an::SpringChains>().chains.push_back(chain);
        auto& lock = w.add<an::FootLock>();
        lock.left_contact = lock.right_contact = 1;
        if (menu) w.world.get<an::Animator>(w.entity)->update_mode = an::AnimatorUpdate::UnscaledTime;
        sim::Simulation session(w.world, kRate);
        double seen = 0;
        sim::System other;
        other.name = "test.frame_seconds";
        other.group = sim::Group::Presentation;
        other.user = &seen;
        other.main = [](ecs::World&, const sim::Tick& tick, void* user) { *static_cast<double*>(user) = tick.dt; };
        JAGE_CHECK(session.add(other) != sim::kNoSystem);
        (void)session.run(1);
        constexpr std::int64_t ns = 16666667;
        session.present(ns, 1);
        show_at(w.world, w.entity, {0, 0, -0.15f}, {});
        if (release) {
            auto& fl = *w.world.get<an::FootLock>(w.entity);
            fl.left_contact = fl.right_contact = 0;
        }
        JAGE_CHECK(session.set_time_scale(menu ? 0.0 : 1.0 / static_cast<double>(frames)));
        std::vector<Sample> samples;
        for (int i = 0; i < 50; ++i) {
            for (int frame = 0; frame < frames; ++frame) session.present(ns, 1);
            const auto pose = an::last_pose(w.world, w.entity);
            JAGE_CHECK(pose.size() == w.rig.size());
            if (pose.size() != w.rig.size()) return samples;
            const auto foot = w.foot_world(0);
            samples.push_back({foot.z, std::max(foot.y, w.foot_world(1).y), pose[2].r.z});
            if (i == 3 && !menu) {
                JAGE_CHECK(session.set_time_scale(0));
                for (int held = 0; held < 20; ++held) session.present(ns, 1);
                const auto still = an::last_pose(w.world, w.entity);
                JAGE_CHECK(still.size() == pose.size() && std::memcmp(still.data(), pose.data(), pose.size() * sizeof(an::Bone)) == 0);
                JAGE_CHECK(session.set_time_scale(1.0 / static_cast<double>(frames)));
            }
        }
        JAGE_CHECK(seen == static_cast<double>(ns) / 1e9);
        return samples;
    };
    for (const bool release : {false, true}) {
        const auto normal = run(1, release, false), slow = run(4, release, false), menu = run(1, release, true);
        JAGE_CHECK(normal.size() == 50 && slow.size() == 50 && menu.size() == 50);
        if (normal.size() != 50 || slow.size() != 50 || menu.size() != 50) return;
        float lift = 0, spring = 0, error = 0, angle = 0;
        for (std::size_t i = 0; i < normal.size(); ++i) {
            lift = std::max(lift, normal[i].lift);
            spring = std::max(spring, std::abs(normal[i].spring - normal.front().spring));
            for (const auto& other : {slow[i], menu[i]}) {
                error = std::max({error, std::abs(normal[i].reach - other.reach), std::abs(normal[i].lift - other.lift)});
                angle = std::max(angle, std::abs(normal[i].spring - other.spring));
            }
        }
        std::printf("    %s: 50 frames at speed 1 and 200 at 0.25, feet %.3f mm apart, spring component %.6f apart\n",
                    release ? "release" : "step", static_cast<double>(error) * 1000, static_cast<double>(angle));
        JAGE_CHECK(spring > 0.001f && angle < 0.001f);
        if (release) JAGE_CHECK(normal.front().reach > 0.1f && std::abs(normal.back().reach) < 0.001f && error < 0.002f);
        else JAGE_CHECK(lift > 0.06f && error < 0.025f);
    }
}

JAGE_TEST(locomotion, an_unscaled_menu_clip_runs_beside_a_frozen_figure) {
    Walker w;
    const auto menu = w.world.create<an::Animator, sc::Transform>();
    *w.world.get<an::Animator>(menu) = *w.world.get_read<an::Animator>(w.entity);
    w.world.get<an::Animator>(menu)->update_mode = an::AnimatorUpdate::UnscaledTime;
    jage::sim::Simulation session(w.world, kRate);
    (void)session.run(2);
    session.present(16666667, 1);
    const auto first = w.foot_world(0);
    const auto tick = w.world.get_read<an::AnimatorState>(menu)->tick;
    JAGE_CHECK(session.set_time_scale(0));
    for (int k = 0; k < 15; ++k) (void)session.frame(16666667);
    const auto local = an::last_pose(w.world, menu);
    JAGE_CHECK(local.size() == w.rig.size());
    if (local.size() != w.rig.size()) return;
    an::Pose model;
    w.rig.to_model(local, model);
    const auto at = model[static_cast<std::size_t>(w.rig.find("LeftFoot"))].t;
    JAGE_CHECK(an::length(an::sub(w.foot_world(0), first)) < 0.0001f && an::length(an::sub(at, first)) > 0.15f);
    JAGE_CHECK(w.world.get_read<an::AnimatorState>(menu)->tick == tick);
}

JAGE_TEST(locomotion, an_unscaled_menu_can_open_before_the_first_step) {
    Walker w;
    w.world.get<an::Animator>(w.entity)->update_mode = an::AnimatorUpdate::UnscaledTime;
    jage::sim::Simulation session(w.world, kRate);
    JAGE_CHECK(session.set_time_scale(0));
    (void)session.frame(16666667);
    const auto first = an::last_pose(w.world, w.entity);
    JAGE_CHECK(first.size() == w.rig.size());
    if (first.size() != w.rig.size()) return;
    const auto at = w.foot_world(0);
    for (int k = 0; k < 15; ++k) (void)session.frame(16666667);
    JAGE_CHECK(an::length(an::sub(w.foot_world(0), at)) > 0.15f);
    const auto frozen = w.foot_world(0);
    const auto def = an::definition_of(w.world, w.entity);
    auto* early = an::state_of(w.world, w.entity);
    JAGE_CHECK(def && early);
    if (!def || !early) return;
    an::reset(*def, *early);
    JAGE_CHECK(an::set_parameter(*def, *early, 0, 0));
    for (int k = 0; k < 10; ++k) (void)session.frame(16666667);
    JAGE_CHECK(an::length(an::sub(w.foot_world(0), frozen)) < 0.0001f && early->tick == 0);
    JAGE_CHECK(!w.world.has<an::AnimatorState>(w.entity));
}

JAGE_TEST(locomotion, a_single_step_in_a_pause_releases_a_foot_once) {
    constexpr std::int64_t ns = 16666667;
    const auto release = [](bool stepped) {
        Walker w(WalkOptions{.curves = false, .markers = false, .idle = true});
        auto& lock = w.add<an::FootLock>();
        lock.left_contact = lock.right_contact = 1;
        jage::sim::Simulation session(w.world, kRate);
        (void)session.run(1);
        session.present(ns, 1);
        show_at(w.world, w.entity, {0, 0, -0.15f}, {});
        auto& held = *w.world.get<an::FootLock>(w.entity);
        held.left_contact = held.right_contact = 0;
        if (stepped) session.pause(true);
        std::array<float, 40> reach{};
        for (auto& sample : reach) {
            if (stepped) {
                (void)session.step_once();
                session.present(0, 1);
                const auto before = w.foot_world(0);
                session.present(ns, 1);
                JAGE_CHECK(an::length(an::sub(w.foot_world(0), before)) < 0.00001f);
            } else {
                (void)session.run(1);
                session.present(ns, 1);
            }
            sample = w.foot_world(0).z;
        }
        return reach;
    };
    const auto running = release(false), stepped = release(true);
    float error = 0;
    for (std::size_t i = 0; i < running.size(); ++i) error = std::max(error, std::abs(running[i] - stepped[i]));
    std::printf("    release over 40 steps: running %.3f mm left, paused %.3f mm left, worst difference %.3f mm\n",
                static_cast<double>(running.back()) * 1000, static_cast<double>(stepped.back()) * 1000, static_cast<double>(error) * 1000);
    JAGE_CHECK(running.front() > 0.1f && std::abs(running.back()) < 0.001f && std::abs(stepped.back()) < 0.001f && error < 0.001f);
}

an::Graph menu_action_graph() {
    auto graph = walk_graph(kClip, kIdle);
    graph.parameters.push_back(an::Parameter{"Go", an::ParameterType::Trigger, 0});
    auto& states = graph.layers[0].states;
    states[0].transitions[0].conditions = {an::Condition{an::ConditionMode::If, "Go", 0, 2}};
    an::Transition back;
    back.destination = "Idle";
    back.has_exit_time = true;
    back.exit_time = 1;
    back.duration = 0.2f;
    states[1].transitions = {back};
    return graph;
}

JAGE_TEST(locomotion, an_unscaled_menu_uses_a_trigger_once_while_paused) {
    const auto play = [](bool paused) {
        Walker w(WalkOptions{.curves = false, .markers = false, .idle = true});
        an::register_graph(kGraph, menu_action_graph());
        w.world.get<an::Animator>(w.entity)->update_mode = an::AnimatorUpdate::UnscaledTime;
        jage::sim::Simulation session(w.world, kRate);
        constexpr std::int64_t ns = 1'000'000'000 / kRate;
        (void)session.run(2);
        session.present(ns, 1);
        if (paused) session.pause(true);
        const auto def = an::definition_of(w.world, w.entity);
        const auto trigger = [&](bool on) {
            JAGE_CHECK(an::set_trigger(*def, *w.world.get<an::AnimatorState>(w.entity), 2, on));
        };
        const auto frame = [&] {
            if (!paused) (void)session.run(1);
            session.present(ns, 1);
        };
        trigger(true);
        int moves = 0;
        for (int k = 0; k < 600; ++k) {
            const auto before = w.foot_world(0);
            frame();
            if (an::length(an::sub(w.foot_world(0), before)) > 0.0001f) ++moves;
        }
        if (paused) {
            JAGE_CHECK(w.world.get_read<an::AnimatorState>(w.entity)->parameters[2] == 1);
            trigger(false);
            frame();
            const auto rest = w.foot_world(0);
            trigger(true);
            for (int k = 0; k < 12; ++k) frame();
            JAGE_CHECK(an::length(an::sub(w.foot_world(0), rest)) > 0.05f);
            for (int k = 0; k < 90; ++k) frame();
            JAGE_CHECK(an::length(an::sub(w.foot_world(0), rest)) < 0.0001f);
            session.pause(false);
            for (int k = 0; k < 12; ++k) {
                (void)session.run(1);
                session.present(ns, 1);
            }
            JAGE_CHECK(w.world.get_read<an::AnimatorState>(w.entity)->parameters[2] == 0);
            JAGE_CHECK(an::length(an::sub(w.foot_world(0), rest)) > 0.05f);
        }
        return moves;
    };
    const int running = play(false), paused = play(true);
    std::printf("    one trigger in 600 frames: moving in %d running and %d paused\n", running, paused);
    JAGE_CHECK(running > 50 && running < 90 && paused == running);
}

JAGE_TEST(locomotion, a_trigger_taken_by_the_step_still_plays_at_real_speed) {
    enum class Pace { Running, Resumed, Slow };
    const auto count = [](Pace pace) {
        Walker w(WalkOptions{.curves = false, .markers = false, .idle = true});
        an::register_graph(kGraph, menu_action_graph());
        w.world.get<an::Animator>(w.entity)->update_mode = an::AnimatorUpdate::UnscaledTime;
        jage::sim::Simulation session(w.world, kRate);
        constexpr std::int64_t ns = 1'000'000'000 / kRate;
        const auto frames = [&](int n) {
            for (int i = 0; i < n; ++i) (void)session.frame(ns);
        };
        frames(10);
        if (pace == Pace::Resumed) {
            session.pause(true);
            frames(30);
            session.pause(false);
            frames(10);
        }
        if (pace == Pace::Slow) {
            JAGE_CHECK(session.set_time_scale(0.25));
            frames(8);
        }
        const auto def = an::definition_of(w.world, w.entity);
        int moves = 0, actions = 0;
        bool walking = false;
        for (int round = 0; round < 3; ++round) {
            JAGE_CHECK(an::set_trigger(*def, *w.world.get<an::AnimatorState>(w.entity), 2, true));
            for (int k = 0; k < 600; ++k) {
                const auto before = w.foot_world(0);
                (void)session.frame(ns);
                if (an::length(an::sub(w.foot_world(0), before)) > 0.0001f) ++moves;
                const bool on = w.world.get_read<an::AnimatorState>(w.entity)->layers[0].state == 1;
                if (on && !walking) ++actions;
                walking = on;
            }
        }
        JAGE_CHECK(actions == 3);
        return moves;
    };
    const int running = count(Pace::Running), resumed = count(Pace::Resumed), slow = count(Pace::Slow);
    std::printf("    three triggers in 1800 frames: moving in %d running, %d resumed, %d at quarter speed\n", running, resumed, slow);
    JAGE_CHECK(running > 200 && running < 240 && std::abs(resumed - running) <= 3 && std::abs(slow - running) <= 3);
}

JAGE_TEST(locomotion, a_menu_takes_play_and_cross_fade_in_a_pause_and_after_it) {
    enum class Mode { Running, Paused, Resumed };
    for (const auto mode : {Mode::Running, Mode::Paused, Mode::Resumed}) {
        Walker w(WalkOptions{.curves = false, .markers = false, .idle = true});
        w.world.get<an::Animator>(w.entity)->update_mode = an::AnimatorUpdate::UnscaledTime;
        jage::sim::Simulation session(w.world, kRate);
        constexpr std::int64_t ns = 1'000'000'000 / kRate;
        const auto warm = [&] { for (int k = 0; k < 10; ++k) (void)session.frame(ns); };
        warm();
        if (mode != Mode::Running) {
            session.pause(true);
            warm();
        }
        if (mode == Mode::Resumed) {
            session.pause(false);
            warm();
        }
        const auto def = an::definition_of(w.world, w.entity);
        const auto& walk = def->graph.layers[0].states[1].name;
        auto& state = *w.world.get<an::AnimatorState>(w.entity);
        JAGE_CHECK(an::set_parameter(*def, state, 0, 0));
        JAGE_CHECK(an::cross_fade(*def, state, 0, walk, 0.1f, true));
        int moves = 0;
        for (int k = 0; k < 20; ++k) {
            const auto before = w.foot_world(0);
            (void)session.frame(ns);
            if (an::length(an::sub(w.foot_world(0), before)) > 0.0001f) ++moves;
        }
        std::printf("    cross-fade in mode %d: moving in %d of 20 frames\n", static_cast<int>(mode), moves);
        JAGE_CHECK(moves >= 16);
        JAGE_CHECK(an::play(*def, *w.world.get<an::AnimatorState>(w.entity), 0, walk, 0.1f));
        session.present(0, 1);
        const auto first = w.foot_world(0);
        JAGE_CHECK(first.z > 0.1f);
        JAGE_CHECK(an::play(*def, *w.world.get<an::AnimatorState>(w.entity), 0, walk, 0.45f));
        session.present(0, 1);
        JAGE_CHECK(first.z - w.foot_world(0).z > 0.2f);
    }
}

JAGE_TEST(locomotion, a_menu_rejoins_the_game_at_its_current_phase) {
    Walker w;
    w.world.get<an::Animator>(w.entity)->update_mode = an::AnimatorUpdate::UnscaledTime;
    jage::sim::Simulation session(w.world, kRate);
    (void)session.run(2);
    session.present(16666667, 1);
    const auto frozen = w.foot_world(0);
    session.pause(true);
    for (int k = 0; k < 15; ++k) (void)session.frame(16666667);
    const auto menu = w.foot_world(0);
    JAGE_CHECK(an::length(an::sub(menu, frozen)) > 0.15f);
    session.pause(false);
    session.present(0, 1);
    JAGE_CHECK(an::length(an::sub(w.foot_world(0), frozen)) < 0.0001f);
}

JAGE_TEST(locomotion, a_sequence_can_direct_and_release_a_paused_pose) {
    Walker w(WalkOptions{.idle = true});
    jage::sim::Simulation session(w.world, kRate);
    (void)session.run(1);
    session.present(16666667, 1);
    const auto rest = w.foot_world(0);
    session.pause(true);
    const an::PoseClip clips[]{{kClip, 0.1f}};
    JAGE_CHECK(an::set_pose_override(w.world, w.entity, clips));
    session.present(16666667, 1);
    JAGE_CHECK(an::length(an::sub(w.foot_world(0), rest)) > 0.1f);
    session.present(16666667, 1);
    JAGE_CHECK(an::length(an::sub(w.foot_world(0), rest)) < 0.0001f);
}

JAGE_TEST(locomotion, a_walk_stands_on_the_drawn_deck_above_a_platform) {
    an::Budget budget;
    budget.probes_per_frame = 2;
    an::set_budget(budget);
    for (const float height : {0.3f, 0.5f, 1.5f}) for (int path : {0, 1, 2}) {
        const bool moves = path != 0;
        const float slope = path == 2 ? 0.12f : 0.0f;
        Walker w;
        auto& placement = w.add<an::FootPlacement>();
        placement.foot_height = kAnkle;
        if (height > 1) placement.probe_depth = 2;
        floor_box(w.world, 0, false);
        const auto deck = floor_box(w.world, height, true);
        ph::sync(w.world);
        float off = 0, drop = 0;
        std::uint32_t probes = 0;
        int contacts = 0;
        for (int k = 0; k < kRate; ++k) {
            const float t = static_cast<float>(k + 1) * kStep;
            const auto turn = an::qaxis_angle({0, 1, 0}, moves ? 0.8f * t : 0.0f);
            const an::Vec3 top{moves ? t : 0, height + (moves ? 0.08f * std::sin(6 * t) : 0), 0};
            // Physics stays at its last step. Both LocalToWorlds hold the picture between steps.
            show_at(w.world, deck, top, an::qmul(turn, an::qaxis_angle({0, 0, 1}, slope)));
            show_at(w.world, w.entity, an::add(top, an::qrotate(turn, {0, 0, t * kClipSpeed})), turn);
            an::tick_world(w.world, static_cast<double>(kStep));
            an::present_world(w.world, 1, kStep);
            const auto model = w.model();
            probes += an::stats().probes;
            drop = std::max(drop, 0.86f - model[1].t.y);
            for (int side : {0, 1}) if (planted(t, side)) {
                const auto foot = static_cast<std::size_t>(w.rig.find(side == 0 ? "LeftFoot" : "RightFoot"));
                off = std::max(off, std::abs(model[foot].t.y - kAnkle - model[foot].t.x * std::tan(slope)));
                ++contacts;
            }
        }
        std::printf("    %.1f m, path %d: %d contacts, %.3f mm off, %.3f mm hip drop, %u probes for %d feet\n",
                    static_cast<double>(height), path, contacts, static_cast<double>(off) * 1000, static_cast<double>(drop) * 1000, probes, 2 * kRate);
        JAGE_CHECK(contacts >= kRate && off < 0.005f && drop < 0.005f + 0.1f * std::tan(slope) && probes == 2 * kRate);
    }
    an::set_budget({});
}

JAGE_TEST(locomotion, feet_follow_the_motors_static_and_one_way_rules_and_the_probe_layers) {
    for (const bool plane : {false, true}) {
        Walker w(WalkOptions{.idle = true});
        w.add<an::FootPlacement>().foot_height = kAnkle;
        w.add<ph::CharacterMotor>().drawn_on_ground = false;
        const auto lower = floor_box(w.world, -0.2f, false);
        const auto deck = floor_box(w.world, 0, true);
        w.world.get<ph::Collider>(deck)->layer = 3;
        if (plane) {
            for (const auto e : {lower, deck, w.entity}) w.world.add(e, ecs::type_id<ph::Body2D>());
            w.world.get<ph::Body2D>(deck)->one_way = true;
        }
        ph::sync(w.world);
        const auto height = [&] {
            w.present();
            return w.foot_world(0).y - kAnkle;
        };
        JAGE_CHECK(std::abs(height()) < 0.005f);
        w.world.get<an::FootPlacement>(w.entity)->layers = 1;
        JAGE_CHECK(std::abs(height() + 0.2f) < 0.005f);
        w.world.get<an::FootPlacement>(w.entity)->layers = ph::kAllLayers;
        w.world.get<ph::CharacterMotor>(w.entity)->statics_only = true;
        JAGE_CHECK(std::abs(height() + 0.2f) < 0.005f);
        w.world.get<ph::CharacterMotor>(w.entity)->statics_only = false;
        if (plane) {
            w.world.get<ph::Body2D>(w.entity)->drop_through = true;
            JAGE_CHECK(std::abs(height() + 0.2f) < 0.005f);
            w.world.get<ph::Body2D>(w.entity)->drop_through = false;
        }
        JAGE_CHECK(std::abs(height()) < 0.005f);
    }
}

JAGE_TEST(locomotion, a_plant_turns_and_tilts_with_its_deck_across_an_origin_move) {
    Walker w(WalkOptions{.idle = true});
    w.add<an::FootPlacement>().foot_height = kAnkle;
    auto& lock = w.add<an::FootLock>();
    lock.left_contact = lock.right_contact = 1;
    const auto origin = w.world.create<sc::SceneOrigin>();
    w.world.get<sc::SceneOrigin>(origin)->space = sc::WorldSpace::Flat;
    const auto deck = floor_box(w.world, 0, true);
    ph::sync(w.world);
    JAGE_CHECK(!ph::has_statics(w.world));
    float off = 0, turned = 0;
    for (int k = 0; k <= kRate; ++k) {
        const float t = static_cast<float>(k) * kStep, shift = k < 30 ? 0.0f : 8.0f;
        w.world.get<sc::SceneOrigin>(origin)->ecef.x = static_cast<double>(shift);
        const an::Vec3 top{t - shift, t * 0.4f, 0};
        const auto yaw = an::qaxis_angle({0, 1, 0}, 1.2f * t);
        const auto roll = an::qaxis_angle({0, 0, 1}, 0.12f * t);
        const auto rotation = an::qmul(yaw, roll);
        show_at(w.world, deck, top, rotation);
        // The figure moves a little relative to the deck, inside the lock's reach.
        const auto root = an::add(top, an::qrotate(yaw, {0, 0, 0.03f * t}));
        show_at(w.world, w.entity, root, yaw);
        an::tick_world(w.world, static_cast<double>(kStep));
        an::present_world(w.world, 1, kStep);
        const auto model = w.model();
        for (int side : {0, 1}) {
            const auto& foot = model[static_cast<std::size_t>(w.rig.find(side == 0 ? "LeftFoot" : "RightFoot"))];
            const auto sole = an::add(an::sub(root, top), an::qrotate(yaw, an::sub(foot.t, {0, kAnkle, 0})));
            const auto local = an::qrotate(an::qconj(rotation), sole);
            off = std::max(off, an::length(an::sub(local, {side == 0 ? 0.1f : -0.1f, 0, 0})));
            turned = std::max(turned, an::qangle(an::qmul(an::qconj(roll), foot.r)));
        }
    }
    std::printf("    locked on a rolling deck alone: %.3f mm and %.4f radians from the plant\n", static_cast<double>(off) * 1000, static_cast<double>(turned));
    JAGE_CHECK(off < 0.005f && turned < 0.01f);
}

JAGE_TEST(locomotion, a_lost_support_gives_the_foot_back_under_the_body) {
    for (const bool gone : {false, true}) {
        Walker w(WalkOptions{.idle = true});
        w.add<an::FootPlacement>().foot_height = kAnkle;
        auto& lock = w.add<an::FootLock>();
        lock.left_contact = lock.right_contact = 1;
        const auto deck = floor_box(w.world, 0, true);
        floor_box(w.world, -0.15f, false);
        ph::sync(w.world);
        w.present();
        if (gone) w.world.destroy(deck);
        else show_at(w.world, deck, {50, 0, 0}, {});
        ph::sync(w.world);
        w.position.y = -0.15f;
        float lift = 0, away = 0;
        for (int i = 0; i < 30; ++i) {
            w.present();
            const auto foot = w.foot_world(0);
            lift = std::max(lift, foot.y - w.position.y - kAnkle);
            away = std::max(away, std::abs(foot.x - 0.1f));
        }
        JAGE_CHECK(lift > 0.005f && away < 0.005f && std::abs(w.foot_world(0).y - w.position.y - kAnkle) < 0.005f);
    }
}

JAGE_TEST(locomotion, a_far_deck_leaves_the_static_walk_bit_identical) {
    Walker w;
    Walker reference({}, false);
    ecs::Entity lift;
    for (Walker* walker : {&w, &reference}) {
        walker->add<an::FootPlacement>().foot_height = kAnkle;
        floor_box(walker->world, -0.04f, false);
        const auto deck = floor_box(walker->world, 0, true);
        show_at(walker->world, deck, {100, 0, 0}, {});
        ph::sync(walker->world);
        if (walker == &w) lift = deck;
    }
    for (int k = 0; k < kRate; ++k) {
        w.step({0, 0, kClipSpeed});
        an::set_ground_probe([&](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
            const auto delta = an::sub(to, from);
            const float len = an::length(delta);
            ph::Hit h;
            if (!ph::static_ray(reference.world, from, {delta.x / len, delta.y / len, delta.z / len}, len, ph::kAllLayers, h)) return false;
            hit = h.point;
            normal = h.normal;
            return true;
        });
        reference.step({0, 0, kClipSpeed});
        an::set_ground_probe({});
        const auto a = w.model(), b = reference.model();
        JAGE_CHECK(a.size() == w.rig.size() && a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(an::Bone)) == 0);
    }
    JAGE_CHECK(std::abs(w.hips_world().y - 0.82f) < 0.005f);
    show_at(w.world, lift, {2, 0, 0}, {});
    ph::sync(w.world);
    show_at(w.world, lift, {}, {});
    w.step({0, 0, kClipSpeed});
    JAGE_CHECK(std::abs(w.hips_world().y - 0.86f) < 0.005f);
}

JAGE_TEST(locomotion, a_fast_slope_carries_the_steps_and_the_landing_place) {
    constexpr float slope = 0.25f;
    for (const bool locked : {false, true}) for (const float speed : {10.0f, 20.0f}) for (const float settle : {0.0f, 0.1f}) {
        Walker w;
        auto& placement = w.add<an::FootPlacement>();
        placement.foot_height = kAnkle;
        placement.settle = settle;
        if (locked) w.add<an::FootLock>().source = an::FootContactSource::Markers;
        floor_box(w.world, -10, false);
        const auto deck = floor_box(w.world, 0.5f, true);
        ph::sync(w.world);
        float off = 0, drop = 0;
        for (int k = 0; k < kRate; ++k) {
            const float t = static_cast<float>(k + 1) * kStep;
            const an::Vec3 top{speed * t, 0.5f, 0};
            show_at(w.world, deck, top, an::qaxis_angle({0, 0, 1}, slope));
            show_at(w.world, w.entity, an::add(top, {0, 0, t * kClipSpeed}), {});
            an::tick_world(w.world, static_cast<double>(kStep));
            an::present_world(w.world, 1, kStep);
            const auto model = w.model();
            drop = std::max(drop, 0.86f - model[1].t.y);
            for (int side : {0, 1}) if (planted(t, side)) {
                const auto foot = static_cast<std::size_t>(w.rig.find(side == 0 ? "LeftFoot" : "RightFoot"));
                off = std::max(off, std::abs(model[foot].t.y - kAnkle - model[foot].t.x * std::tan(slope)));
            }
        }
        std::printf("    slope lock %d, settle %.2f, %4.1f m/s: %.2f mm off, %.2f mm hip drop\n", locked ? 1 : 0, static_cast<double>(settle), static_cast<double>(speed), static_cast<double>(off) * 1000, static_cast<double>(drop) * 1000);
        JAGE_CHECK(off < 0.005f);
    }
}

// Foot placement on flat ground leaves a walk as it is: the swing keeps its lift and the hips their height.
JAGE_TEST(locomotion, foot_placement_keeps_a_swinging_foots_lift_and_the_hips_on_flat_ground) {
    Walker w;
    w.add<an::FootPlacement>().foot_height = kAnkle;
    float highest = 0, lowest_hips = 1e9f, lowest_foot = 1e9f;
    for (int k = 0; k < 2 * kRate; ++k) {
        w.step({0, 0, kClipSpeed});
        const an::Pose m = w.model();
        highest = std::max(highest, m[static_cast<std::size_t>(w.rig.find("LeftFoot"))].t.y);
        lowest_foot = std::min(lowest_foot, m[static_cast<std::size_t>(w.rig.find("LeftFoot"))].t.y);
        lowest_hips = std::min(lowest_hips, m[1].t.y);
    }
    std::printf("    under foot placement on flat ground the left ankle swings up to %.4f m (the clip: %.4f), stands at %.4f, the hips stay at %.4f m\n", static_cast<double>(highest), static_cast<double>(kAnkle + 0.12f), static_cast<double>(lowest_foot), static_cast<double>(lowest_hips));
    JAGE_CHECK(std::fabs(highest - (kAnkle + 0.12f)) < 0.002f);
    JAGE_CHECK(std::fabs(lowest_foot - kAnkle) < 0.002f);
    JAGE_CHECK(std::fabs(lowest_hips - 0.86f) < 0.002f);
}

// Clips that carry their travel in the motion table need no animation_velocity: the animator reads what they cover,
// at the state's rate, and exposes the same travel as RootMotion.
JAGE_TEST(locomotion, the_warps_read_the_clips_travel_from_their_motion_tables) {
    WalkOptions o;
    o.travel = true;
    Walker w(o);
    (void)w.add<an::CapsuleMotion>();
    (void)w.add<an::StrideWarp>();
    const float drift = stance_drift(w, {0, 0, kClipSpeed * 1.5f}, 2);
    const std::shared_ptr<const an::Definition> def = an::definition_of(w.world, w.entity);
    JAGE_CHECK(def != nullptr);
    if (def == nullptr) return;
    std::vector<an::PlayingClip> playing;
    an::playing_clips(*def, *w.world.get<an::AnimatorState>(w.entity), 1.0f, playing);
    const an::Vec3 travel = an::travel_velocity(*def, playing);
    const an::RootMotion* root = w.world.get<an::RootMotion>(w.entity);
    std::printf("    travel %.4f m/s from the motion table (the clip: %.4f), root motion %.5f m a step, stance drift %.4f m at 1.5 times\n", static_cast<double>(travel.z), static_cast<double>(kClipSpeed), static_cast<double>(root != nullptr ? root->delta_position.z : 0.0f), static_cast<double>(drift));
    JAGE_CHECK(playing.size() == 1 && std::fabs(playing[0].weight - 1.0f) < 1e-6f);
    JAGE_CHECK(std::fabs(travel.z - kClipSpeed) < 1e-3f && std::fabs(travel.x) < 1e-4f);
    JAGE_CHECK(root != nullptr && std::fabs(root->delta_position.z - kClipSpeed * kStep) < 1e-4f);
    JAGE_CHECK(drift < 0.01f);
    // twice the playback rate covers twice the ground
    (void)an::set_parameter(*def, *w.world.get<an::AnimatorState>(w.entity), 0, 2.0f);
    w.step({0, 0, kClipSpeed});
    an::playing_clips(*def, *w.world.get<an::AnimatorState>(w.entity), 1.0f, playing);
    JAGE_CHECK(std::fabs(an::travel_velocity(*def, playing).z - 2 * kClipSpeed) < 2e-3f);
}

// A capsule that moves straight back on a forward clip: the turn stays on its side whatever the sideways noise says,
// and with the whole circle allowed it takes the short way across straight back.
JAGE_TEST(locomotion, orientation_warp_keeps_its_side_when_the_capsule_moves_straight_back) {
    for (const float limit : {90.0f, 180.0f}) {
        Walker w;
        w.add<an::CapsuleMotion>().animation_velocity = {0, 0, kClipSpeed};
        an::OrientationWarp& o = w.add<an::OrientationWarp>();
        o.max_degrees = limit;
        auto hips_yaw = [&] { const an::Vec3 f = an::qrotate(w.model()[1].r, {0, 0, 1}); return std::atan2(f.x, f.z) * 180.0f / 3.14159265f; };
        float least = 1e9f, largest_step = 0, previous = 0;
        for (int k = 0; k < 2 * kRate; ++k) {
            w.step({k % 2 == 0 ? 0.002f : -0.002f, 0, -kClipSpeed});
            const float yaw = hips_yaw();
            float step = std::fabs(yaw - previous);
            if (step > 180) step = 360 - step;
            if (k > 0) largest_step = std::max(largest_step, step);
            if (k >= kRate) least = std::min(least, std::fabs(yaw));
            previous = yaw;
        }
        std::printf("    limit %.0f: straight back with sideways noise the hips stay at %.2f degrees or more, %.2f degrees the largest frame\n", static_cast<double>(limit), static_cast<double>(least), static_cast<double>(largest_step));
        JAGE_CHECK(least > limit - 0.5f);
        JAGE_CHECK(largest_step < 360.0f * kStep + 0.1f);
    }
}

// A capsule that changes its speed in one frame: the stride follows at `rate`, not in that frame.
JAGE_TEST(locomotion, stride_warp_follows_a_new_speed_at_its_rate) {
    Walker w;
    w.add<an::CapsuleMotion>().animation_velocity = {0, 0, kClipSpeed};
    (void)w.add<an::StrideWarp>();
    Walker twin(WalkOptions{}, false);
    const std::size_t foot = static_cast<std::size_t>(w.rig.find("LeftFoot"));
    auto ratio = [&] { return w.model()[foot].t.z / twin.model()[foot].t.z; };
    for (int k = 0; k < 6; ++k) { w.step({0, 0, kClipSpeed}); twin.step({0, 0, kClipSpeed}); }
    JAGE_CHECK(std::fabs(ratio() - 1.0f) < 1e-3f);
    w.step({0, 0, kClipSpeed * 1.5f});
    twin.step({0, 0, kClipSpeed});
    const float first = ratio();
    for (int k = 0; k < 6; ++k) { w.step({0, 0, kClipSpeed * 1.5f}); twin.step({0, 0, kClipSpeed}); }
    const float seventh = ratio();
    for (int k = 0; k < 10; ++k) { w.step({0, 0, kClipSpeed * 1.5f}); twin.step({0, 0, kClipSpeed}); }
    std::printf("    from 1 to 1.5 times the speed at rate 2: ratio %.4f after one frame, %.4f after seven, %.4f after seventeen\n", static_cast<double>(first), static_cast<double>(seventh), static_cast<double>(ratio()));
    JAGE_CHECK(std::fabs(first - (1 + 2 * kStep)) < 2e-3f);
    JAGE_CHECK(std::fabs(seventh - (1 + 14 * kStep)) < 2e-3f);
    JAGE_CHECK(std::fabs(ratio() - 1.5f) < 2e-3f);
}

// A foot that turns on the spot under its lock lets go at max_turn and waits for its next plant.
JAGE_TEST(locomotion, foot_lock_breaks_beyond_max_turn_and_arms_at_the_next_plant) {
    const an::Skeleton rig = biped();
    const int foot = rig.find("LeftFoot");
    an::FootLockState st;
    const an::FootLockSettings settings;
    auto yaw_off = [&](float degrees, bool contact) {
        an::PoseSpace ps{&rig, rig.rest, {}};
        ps.build();
        const an::Bone to_world{{0, 0, 0}, an::qaxis_angle({0, 1, 0}, degrees * 3.14159265f / 180.0f), {1, 1, 1}};
        const an::Quat animated = an::compose(to_world, ps.model[static_cast<std::size_t>(foot)]).r;
        an::foot_lock(ps, st, foot, contact, to_world, settings, kStep);
        return an::qangle(an::qmul(an::compose(to_world, ps.model[static_cast<std::size_t>(foot)]).r, an::qconj(animated))) * 180.0f / 3.14159265f;
    };
    float held = 0, after_break = 1e9f;
    int broke_at = -1;
    for (int degrees = 0; degrees <= 90; ++degrees) {
        const float off = yaw_off(static_cast<float>(degrees), true);
        if (st.planted) held = off;
        else if (broke_at < 0) broke_at = degrees;
        after_break = off;
    }
    std::printf("    the capsule turning a degree a frame: the locked foot is %.2f degrees off the animation when the lock breaks at %d, %.3f at 90\n", static_cast<double>(held), broke_at, static_cast<double>(after_break));
    JAGE_CHECK((broke_at == 60 || broke_at == 61) && std::fabs(held - 60.0f) < 1.1f);
    JAGE_CHECK(st.broken && after_break < 0.1f);
    // the contact that never fell does not lock again; a lift and a plant do
    (void)yaw_off(90, false);
    JAGE_CHECK(!st.broken && !st.planted);
    (void)yaw_off(90, true);
    JAGE_CHECK(st.planted && yaw_off(100, true) > 9.9f);
}

// A stand shoved 0.15 m or turned 50 degrees: the feet step back under the body one after the other; without steps they stay behind.
JAGE_TEST(locomotion, a_shoved_stand_steps_back_under_its_body) {
    WalkOptions o;
    o.idle = true;
    o.curves = o.markers = false;
    for (const bool steps : {true, false}) for (const bool turn : {false, true}) {
        Walker w(o);
        an::FootLock& lock = w.add<an::FootLock>();
        lock.left_contact = lock.right_contact = 1;
        if (!steps) lock.step_distance = lock.step_turn = 0;
        for (int k = 0; k < 30; ++k) w.step({});
        const an::Quat round = turn ? an::qaxis_angle({0, 1, 0}, 50 * 3.14159265f / 180) : an::Quat{};
        const an::Vec3 rest[2] = {w.foot_world(0), w.foot_world(1)};
        if (!turn) w.position.z -= 0.15f;
        const auto place = [&](int side) {
            const an::Vec3 at = w.foot_world(side);
            return an::add(w.position, an::qrotate(round, an::sub(at, w.position)));
        };
        float highest[2] = {}, largest = 0;
        bool both = false;
        an::Vec3 before[2] = {rest[0], rest[1]};
        for (int k = 0; k < 90; ++k) {
            w.world.get<sc::Transform>(w.entity)->position = w.position;
            w.world.get<sc::Transform>(w.entity)->rotation = round;
            w.world.get<sc::LocalToWorld>(w.entity)->value = sc::Mat4::translation(w.position.x, w.position.y, w.position.z) * sc::Mat4::rotation(round);
            an::tick_world(w.world, static_cast<double>(kStep));
            an::present_world(w.world, 1.0f, kStep);
            int lifted = 0;
            for (int side = 0; side < 2; ++side) {
                const an::Vec3 at = place(side);
                highest[side] = std::max(highest[side], at.y - rest[side].y);
                lifted += at.y - rest[side].y > 0.02f ? 1 : 0;
                largest = std::max(largest, an::length(an::sub(at, before[side])));
                before[side] = at;
            }
            both = both || lifted == 2;
        }
        float off = 0;
        for (int side = 0; side < 2; ++side) {
            const an::Vec3 clip = an::add(w.position, an::qrotate(round, rest[side]));
            off = std::max(off, an::length(an::sub(place(side), clip)));
        }
        std::printf("    %s %s: feet %.4f m from the animation after 1.5 s, lifted %.3f and %.3f m, %.3f m a frame at most\n", turn ? "turned" : "shoved", steps ? "with steps" : "without",
                    static_cast<double>(off), static_cast<double>(highest[0]), static_cast<double>(highest[1]), static_cast<double>(largest));
        if (steps) JAGE_CHECK(off < 0.001f && highest[0] > 0.04f && highest[1] > 0.04f && !both && largest < 0.04f);
        else JAGE_CHECK(off > (turn ? 0.05f : 0.14f) && highest[0] < 0.02f && highest[1] < 0.02f);
    }
}

// Shoved to any side, turned, or both: no foot comes down in the other one or beyond it, on a narrow, a usual and a wide stance, small and large.
JAGE_TEST(locomotion, a_step_comes_down_on_its_own_side_of_the_other_foot) {
    struct Case { const char* name; float speed, seconds, turning; };  // metres a second for that long, degrees a second
    for (const float half : {0.05f, 0.1f, 0.18f}) for (const float size : {0.5f, 1.0f, 1.6f}) for (const Case& k : {Case{"shoved at once", 18, 1.0f / 60, 0}, Case{"pushed", 1.4f, 0.5f, 0}, Case{"turned", 0, 1, 120}, Case{"pushed and turned", 1, 0.8f, 90}}) {
        an::Skeleton rig = matching_rig::biped();
        rig.rest[4].t.x = half, rig.rest[7].t.x = -half;
        float nearest = 1e9f, home = 0;
        int steps = 0;
        for (int side = 0; side < 8; ++side) {
            const float a = static_cast<float>(side) * 0.785398163f;
            std::array<an::FootLockState, 2> locks{};
            an::FootLockSettings settings;
            settings.step_distance = 0.1f * size, settings.step_turn = 0.6f, settings.max_distance = 0.9f * size, settings.max_turn = 2;
            an::Bone body{{0, 0, 0}, {}, {size, size, size}};
            float yaw = 0;
            std::array<bool, 2> was{};
            for (int i = 0; i < 300; ++i) {
                const float t = static_cast<float>(i - 30) * kStep;
                if (t >= 0 && t < k.seconds - 1e-4f) {
                    body.t = an::add(body.t, {std::sin(a) * k.speed * size * kStep, 0, std::cos(a) * k.speed * size * kStep});
                    yaw += k.turning * 0.0174532925f * kStep;
                    body.r = an::qaxis_angle({0, 1, 0}, yaw);
                }
                an::PoseSpace ps{&rig, rig.rest, {}};
                ps.build();
                settings.across = an::qrotate(body.r, {1, 0, 0});
                const std::array<an::Bone, 2> pose{ps.model[6], ps.model[9]};
                const std::array<float, 2> contacts{1, 1};
                an::foot_step(locks, pose, contacts, body, settings, kStep);
                for (std::size_t f = 0; f < 2; ++f) an::foot_lock(ps, locks[f], f == 0 ? 6 : 9, true, body, settings, kStep);
                const auto stands = [&](std::size_t f) { return locks[f].planted ? locks[f].position : an::add(an::compose(body, pose[f]).t, an::mul(locks[f].offset, locks[f].influence())); };
                for (std::size_t f = 0; f < 2; ++f) {
                    const bool lands = was[f] && !locks[f].stepping;
                    was[f] = locks[f].stepping;
                    if (!lands) continue;
                    ++steps;
                    nearest = std::min(nearest, an::dot(an::sub(stands(0), stands(1)), settings.across) / (2 * half * size));
                }
                if (i == 299) for (std::size_t f = 0; f < 2; ++f) home = std::max(home, an::length(an::sub(stands(f), an::compose(body, pose[f]).t)) / size);
            }
        }
        std::printf("    %s, feet %.0f cm apart, %.1f times as large: %d steps to 8 sides, the nearest came down %.2f of the stance's width from the other foot; at the end %.0f mm from their places\n", k.name, static_cast<double>(half * 200),
                    static_cast<double>(size), steps, static_cast<double>(nearest), static_cast<double>(home * 1000));
        JAGE_CHECK(steps >= 8 && nearest > 0.49f && home < 0.101f);
    }
}

// A stand whose body moved on lets its left foot go: at the contact's end, at a break under the contact, or with the contact back while the foot is on its way.
JAGE_TEST(locomotion, a_released_foot_goes_back_to_the_clip_in_an_arc_and_does_not_slide) {
    enum class Way { Lift, Break, Again };
    struct Case { Way way; float moved, height; };
    WalkOptions o;
    o.idle = true;
    o.curves = o.markers = false;
    o.toes = 0.14f;
    for (const bool placed : {false, true}) for (const Case c : {Case{Way::Lift, 0.2f, 0}, Case{Way::Lift, 0.2f, 0.05f}, Case{Way::Lift, 0.08f, 0.05f}, Case{Way::Break, 0.2f, 0}, Case{Way::Break, 0.2f, 0.05f}, Case{Way::Again, 0.2f, 0.05f}}) {
        Walker w(o);
        an::FootLock& lock = w.add<an::FootLock>();
        lock.left_contact = lock.right_contact = 1;
        lock.release_height = c.height;
        if (c.way == Way::Break) lock.max_distance = 0.15f;
        const float lock_step = lock.step_height;  // a foot whose lock broke under its contact steps
        if (placed) w.add<an::FootPlacement>().foot_height = kAnkle;
        for (int k = 0; k < 30; ++k) w.step({});
        const an::Vec3 rest = w.foot_world(0);
        w.position.z += c.moved;
        if (c.way != Way::Break) w.world.get<an::FootLock>(w.entity)->left_contact = 0;
        float slide = 0, highest = 0, drops = 0;
        an::Vec3 before = rest;
        for (int k = 0; k < 40; ++k) {
            // 0.25 s over the toes, 0.15 s back
            if (c.way == Way::Again && k == 20) w.world.get<an::FootLock>(w.entity)->left_contact = 1;
            w.step({});
            const an::Vec3 at = w.foot_world(0);
            if (at.y - rest.y < 0.015f) slide += std::hypot(at.x - before.x, at.z - before.z);
            highest = std::max(highest, at.y - rest.y);
            drops = std::max(drops, std::fabs(at.y - before.y));
            before = at;
        }
        const float off = std::hypot(before.x - rest.x, before.z - rest.z - c.moved);
        static constexpr const char* kWays[] = {"lifted", "broken", "planted again"};
        std::printf("    %s%s, %.2f m from the clip, release_height %.2f: slides %.4f m on the floor, highest %.4f m, %.4f m up or down a frame at most, ends %.4f m from the clip\n", kWays[static_cast<int>(c.way)], placed ? " with foot placement" : "",
                    static_cast<double>(c.moved), static_cast<double>(c.height), static_cast<double>(slide), static_cast<double>(highest), static_cast<double>(drops), static_cast<double>(off));
        // without foot placement the hips stay up, so the leg lifts the foot it cannot reach
        const float reach = placed ? 0.001f : 0.025f;
        if (c.way == Way::Break) JAGE_CHECK(std::fabs(highest - lock_step) < 0.001f && slide < 0.02f);
        else if (c.height <= 0 || c.moved < 0.1f) JAGE_CHECK(highest < reach && slide > 0.9f * std::min(c.moved, 0.15f));
        else {
            JAGE_CHECK(highest > 0.9f * c.height && highest < c.height + 0.002f && std::fabs(before.y - rest.y) < 0.0005f);
            JAGE_CHECK(slide < 0.02f && drops < 4.2f * c.height * kStep / 0.15f);
        }
        if (c.way != Way::Again) JAGE_CHECK(off < 0.001f);
    }
}

// A foot that comes down on its toes or its heel stands flat as soon as the clip has it flat, and its toes never go under the ground.
JAGE_TEST(locomotion, a_locked_foot_that_lands_on_its_toes_or_its_heel_comes_flat_with_the_clip) {
    constexpr float kToes = kAnkle - 0.06f;  // of a flat foot, above the ground
    for (const float strike : {0.35f, -0.35f}) {
        const WalkOptions o{.toes = 0.14f, .strike = strike};
        Walker w(o);
        w.add<an::FootLock>();
        w.add<an::FootPlacement>().foot_height = kAnkle;
        const auto toes = [](const Walker& a) { return an::add(a.position, a.model()[static_cast<std::size_t>(a.rig.find("LeftToes"))].t); };
        float lowest = 1, off = 0, slide = 0, frame = 0;
        an::Vec3 before{};
        for (int k = 0; k < 3 * kRate; ++k) {
            w.step({0, 0, kClipSpeed * 0.7f});
            const an::Vec3 at = toes(w);
            const float phase = foot_phase(w.phase(), 0);
            if (k > kRate) {
                lowest = std::min(lowest, at.y);
                if (phase > 0.15f && phase < kStance - 0.02f) { off = std::max(off, std::fabs(at.y - kToes)); slide = std::max(slide, std::hypot(at.x - before.x, at.z - before.z)); }
                if (phase < kStance - 0.02f) frame = std::max(frame, std::fabs(at.y - before.y));
            }
            before = at;
        }
        std::printf("    down on the %s: toes %.4f m above the ground at the lowest, %.4f m off a flat foot's in the stance, %.5f m a frame along it, %.4f m a frame up or down\n", strike > 0 ? "toes" : "heel", static_cast<double>(lowest), static_cast<double>(off),
                    static_cast<double>(slide), static_cast<double>(frame));
        JAGE_CHECK(lowest > kToes - 0.004f);
        JAGE_CHECK(off < 0.004f && slide < 0.0005f && frame < 0.02f);
    }
}

// The capsule's skin is no part of foot_height: a value off the rest pose's ankles names the right one, once for an avatar.
JAGE_TEST(locomotion, a_foot_height_off_the_avatars_ankles_is_told_once) {
    const auto told = [](float foot_height, bool stands) {
        WalkOptions o;
        o.toes = 0.14f;
        o.stands = stands;
        Walker first(o), second(o, false);
        std::vector<std::string> lines;
        void* prev_user = nullptr;
        const jage::core::DiagnosticSink prev_sink = jage::core::diagnostic_sink(&prev_user);
        jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            if (d.message.find("foot_height") != std::string_view::npos) static_cast<std::vector<std::string>*>(u)->emplace_back(d.message);
        }, &lines);
        for (Walker* w : {&first, &second}) {
            w->add<an::FootPlacement>().foot_height = foot_height;
            for (int k = 0; k < 5; ++k) w->step({});
        }
        jage::core::replace_diagnostic_sink(prev_sink, prev_user);
        for (const std::string& line : lines) std::printf("    %s\n", line.c_str());
        return lines;
    };
    const std::vector<std::string> off = told(kAnkle - 0.025f, true);
    JAGE_CHECK(off.size() == 1 && off.front().find("set foot_height to 0.080") != std::string::npos);
    JAGE_CHECK(told(kAnkle, true).empty());
    JAGE_CHECK(told(kAnkle - 0.025f, false).empty());
}

// A walk under the warps, the lock and foot placement at 0.7 times the clip's speed: with no release height, and with one no foot is ever far enough for, the poses are those of the lock without it.
JAGE_TEST(locomotion, a_release_height_of_zero_leaves_every_pose_as_it_was) {
    const auto walked = [](float height, float step) {
        WalkOptions o;
        o.travel = true;
        o.toes = 0.14f;
        Walker w(o);
        w.add<an::CapsuleMotion>();
        w.add<an::StrideWarp>();
        w.add<an::OrientationWarp>();
        w.add<an::FootPlacement>().foot_height = kAnkle;
        an::FootLock& lock = w.add<an::FootLock>();
        lock.release_height = height;
        lock.step_distance = step;
        lock.max_distance = 0.12f;
        std::uint64_t hash = 0;
        for (int k = 0; k < 240; ++k) {
            w.step(k < 120 ? an::Vec3{0, 0, 0.4f * kClipSpeed} : an::Vec3{0.7f * kClipSpeed, 0, 0});
            const an::Pose pose = an::last_pose(w.world, w.entity);
            hash = jage::core::xxh64(pose.data(), pose.size() * sizeof(an::Bone), hash);
        }
        return hash;
    };
    const std::uint64_t none = walked(0, 0.1f), never = walked(0.05f, 10), lifted = walked(0.05f, 0.05f);
    std::printf("    release_height 0: %016llx, 0.05 with a step_distance of 10 m: %016llx, 0.05: %016llx\n", static_cast<unsigned long long>(none), static_cast<unsigned long long>(never), static_cast<unsigned long long>(lifted));
    JAGE_CHECK(never == none && lifted != none);
}

JAGE_TEST(locomotion, a_markerless_stand_holds_the_last_plant_then_steps_home) {
    Walker w(WalkOptions{.curves = false, .idle = true});
    w.add<an::FootLock>().source = an::FootContactSource::Markers;
    w.add<an::FootPlacement>().foot_height = kAnkle;
    for (int k = 0; k < 5; ++k) w.step({});
    w.speed(1);
    for (int k = 0; k < kRate + 6; ++k) w.step({0, 0, kClipSpeed});
    const auto at = w.foot_world(0);
    w.speed(0);
    float slide = 0, highest = 0;
    for (int k = 0; k < 90; ++k) {
        w.step({});
        const auto foot = w.foot_world(0);
        highest = std::max(highest, foot.y - kAnkle);
        if (highest < 0.005f) slide = std::max(slide, std::abs(foot.z - at.z));
    }
    const float home = std::abs(w.foot_world(0).z - w.position.z);
    std::printf("    stop %.3f m from home: slid %.3f mm, lifted %.3f m, ended %.3f m off\n", static_cast<double>(at.z - w.position.z),
                static_cast<double>(slide) * 1000, static_cast<double>(highest), static_cast<double>(home));
    JAGE_CHECK(std::abs(at.z - w.position.z) > 0.1f && slide < 0.005f && highest > 0.04f && home < 0.005f);
}

JAGE_TEST(locomotion, a_markerless_stand_steps_round_a_quarter_turn) {
    Walker w(WalkOptions{.curves = false, .idle = true});
    w.add<an::FootLock>().source = an::FootContactSource::Markers;
    w.add<an::FootPlacement>().foot_height = kAnkle;
    std::array<float, 2> highest{};
    bool both = false;
    for (int k = -15; k <= 3 * kRate; ++k) {
        const float turn = 1.570796327f * std::clamp(static_cast<float>(k) / (2 * kRate), 0.0f, 1.0f);
        show_at(w.world, w.entity, {}, an::qaxis_angle({0, 1, 0}, turn));
        an::tick_world(w.world, static_cast<double>(kStep));
        an::present_world(w.world, 1, kStep);
        int up = 0;
        for (int side : {0, 1}) {
            const float lift = w.foot_world(side).y - kAnkle;
            auto& high = highest[static_cast<std::size_t>(side)];
            high = std::max(high, lift);
            if (lift > 0.01f) ++up;
        }
        both = both || up == 2;
    }
    std::array<float, 2> contacts{};
    JAGE_CHECK(an::foot_contacts(w.world, w.entity, contacts) && contacts[0] == 1 && contacts[1] == 1);
    JAGE_CHECK(highest[0] > 0.04f && highest[1] > 0.04f && !both);
}

JAGE_TEST(locomotion, fifty_walkers_and_their_replacements_check_each_take_once) {
    Walker w(WalkOptions{.curves = false, .markers = false, .idle = true});
    w.add<an::FootLock>().source = an::FootContactSource::Markers;
    const auto add = [&] {
        const auto e = w.world.create<an::Animator, an::FootLock, sc::Transform>();
        *w.world.get<an::Animator>(e) = *w.world.get_read<an::Animator>(w.entity);
        w.world.get<an::FootLock>(e)->source = an::FootContactSource::Markers;
        return e;
    };
    std::array<ecs::Entity, 49> others{};
    for (auto& e : others) e = add();
    w.step({});
    const auto def = an::definition_of(w.world, w.entity);
    JAGE_CHECK(def && def->clips.size() == 2 && jage::core::latest_value("anim-stand-checks", true) == 2);
    for (auto& e : others) {
        w.world.destroy(e);
        e = add();
    }
    w.step({});
    JAGE_CHECK(jage::core::latest_value("anim-stand-checks", true) == 0);
    std::array<float, 2> c{};
    JAGE_CHECK(an::foot_contacts(w.world, others.back(), c) && c[0] == 1 && c[1] == 1);
    w.world.get<an::FootLock>(others.back())->enabled = false;
    w.step({});
    JAGE_CHECK(an::foot_contacts(w.world, others.back(), c) && c[0] == 0 && c[1] == 0);
}

JAGE_TEST(locomotion, a_moving_take_and_a_marked_stand_keep_their_own_contacts) {
    Walker w(WalkOptions{.curves = false, .markers = false, .idle = true});
    auto marked = idle_clip(w.rig);
    marked.markers = {{0, "plant.R"}, {0.5f, "lift.R"}};
    an::register_clip(kIdle, marked);
    w.add<an::FootLock>().source = an::FootContactSource::Markers;
    std::array<float, 2> c{};
    w.step({});
    JAGE_CHECK(an::foot_contacts(w.world, w.entity, c) && c[0] == 0 && c[1] == 1);
    auto* lock = w.world.get<an::FootLock>(w.entity);
    lock->enabled = false;
    JAGE_CHECK(an::foot_contacts(w.world, w.entity, c) && c[0] == 0 && c[1] == 1);
    lock->source = an::FootContactSource::Curves;
    lock->left_contact = 1;
    JAGE_CHECK(an::foot_contacts(w.world, w.entity, c) && c[0] == 1 && c[1] == 0);
    *lock = {};
    lock->source = an::FootContactSource::Markers;
    w.speed(1);
    for (int k = 0; k < kRate; ++k) {
        w.step({0, 0, kClipSpeed});
        if (k > 15) JAGE_CHECK(an::foot_contacts(w.world, w.entity, c) && c[0] == 0 && c[1] == 0);
    }
    an::register_clip(kIdle, idle_clip(w.rig));
    Walker still(WalkOptions{.idle = true}, false);
    still.add<an::FootLock>().source = an::FootContactSource::Markers;
    still.step({});
    JAGE_CHECK(an::foot_contacts(still.world, still.entity, c) && c[0] == 1 && c[1] == 1);
}

// A state without contact curves after one with them: the contact fields read lifted, so the walk's last plant is not
// held through the stand.
JAGE_TEST(locomotion, a_state_without_contact_curves_lets_the_locked_feet_go) {
    WalkOptions o;
    o.idle = true;
    Walker w(o);
    Walker twin(o, false);
    (void)w.add<an::FootLock>();
    const an::Vec3 velocity{0, 0, kClipSpeed * 0.7f};
    for (int k = 0; k < 3; ++k) { w.step({}); twin.step({}); }
    w.speed(1);
    twin.speed(1);
    for (int k = 0; k < 40; ++k) { w.step(velocity); twin.step(velocity); }
    const an::FootLock* lock = w.world.get<an::FootLock>(w.entity);
    const float walking = lock->left_contact + lock->right_contact;
    w.speed(0);
    twin.speed(0);
    for (int k = 0; k < 30; ++k) { w.step({}); twin.step({}); }
    float gap = 0;
    for (int side = 0; side < 2; ++side) gap = std::max(gap, an::length(an::sub(w.foot_world(side), twin.foot_world(side))));
    std::printf("    contacts %.1f in the walk, %.1f and %.1f in the stand after it; the feet %.5f m from the animation\n", static_cast<double>(walking), static_cast<double>(lock->left_contact), static_cast<double>(lock->right_contact), static_cast<double>(gap));
    JAGE_CHECK(walking >= 1.0f);
    JAGE_CHECK(lock->left_contact == 0.0f && lock->right_contact == 0.0f);
    JAGE_CHECK(gap < 1e-4f);
}

// A crossfade from the stand to the walk at a render alpha between the ticks: the playing clips' shares sum to one and
// the travel is the walk's by its share, through the tick that ends the transition as well.
JAGE_TEST(locomotion, playing_clips_share_a_transition_by_its_progress_at_the_render_alpha) {
    WalkOptions o;
    o.idle = true;
    o.travel = true;
    Walker w(o);
    (void)w.add<an::CapsuleMotion>();
    for (int k = 0; k < 3; ++k) w.step({});
    w.speed(1);
    const std::shared_ptr<const an::Definition> def = an::definition_of(w.world, w.entity);
    JAGE_CHECK(def != nullptr);
    if (def == nullptr) return;
    std::vector<an::PlayingClip> playing;
    float worst_sum = 0, worst_travel = 0, previous_share = 0;
    int blended = 0;
    bool rising = true;
    for (int k = 0; k < 20; ++k) {
        w.step({});
        const an::AnimatorLayerState& ls = w.world.get<an::AnimatorState>(w.entity)->layers[0];
        for (const float alpha : {0.25f, 1.0f}) {
            an::playing_clips(*def, *w.world.get<an::AnimatorState>(w.entity), alpha, playing);
            float sum = 0, walk = 0;
            for (const an::PlayingClip& pc : playing) { sum += pc.weight; if (def->clips[static_cast<std::size_t>(pc.clip)].name == "Walk") walk += pc.weight; }
            worst_sum = std::max(worst_sum, std::fabs(sum - 1.0f));
            worst_travel = std::max(worst_travel, std::fabs(an::travel_velocity(*def, playing).z - walk * kClipSpeed));
            if (ls.next >= 0) {
                const float progress = ls.previous_progress + (ls.progress - ls.previous_progress) * alpha;
                JAGE_CHECK(std::fabs(walk - progress) < 1e-5f);
                if (playing.size() == 2) ++blended;
            }
            if (walk + 1e-6f < previous_share) rising = false;
            previous_share = walk;
        }
    }
    std::printf("    across a 0.2 s crossfade: %d blended samples, the shares off one by %.6f at most, the travel off the walk's share by %.5f m/s\n", blended, static_cast<double>(worst_sum), static_cast<double>(worst_travel));
    JAGE_CHECK(blended >= 20 && rising);
    JAGE_CHECK(worst_sum < 1e-5f && worst_travel < 1e-3f);
    JAGE_CHECK(std::fabs(previous_share - 1.0f) < 1e-6f);
}

// A character that missed a frame of modifiers (the budget) starts its lock afresh: the foot is planted where the
// animation shows it then, without a step from the old lock, and held from there.
JAGE_TEST(locomotion, a_missed_frame_of_modifiers_plants_the_lock_afresh) {
    Walker w;
    Walker twin(WalkOptions{}, false);
    (void)w.add<an::FootLock>();
    const an::Vec3 velocity{0, 0, kClipSpeed * 0.7f};
    for (int k = 0; k < 20; ++k) { w.step(velocity); twin.step(velocity); }
    JAGE_CHECK(planted(w.phase(), 0));
    const float held = an::length(an::sub(w.foot_world(0), twin.foot_world(0)));
    an::Budget none;
    none.full_characters = 0;
    an::set_budget(none);
    w.step(velocity);
    an::set_budget(an::Budget{});
    twin.step(velocity);
    w.step(velocity);
    twin.step(velocity);
    const float resumed = an::length(an::sub(w.foot_world(0), twin.foot_world(0)));
    const an::Vec3 at = w.foot_world(0);
    float drift = 0;
    for (int k = 0; k < 8; ++k) { w.step(velocity); drift = std::max(drift, an::length(an::sub(w.foot_world(0), at))); }
    JAGE_CHECK(planted(w.phase(), 0));
    std::printf("    the lock held the foot %.4f m from the animation; after a frame without modifiers it is %.5f m from it and stays within %.5f m\n", static_cast<double>(held), static_cast<double>(resumed), static_cast<double>(drift));
    JAGE_CHECK(held > 0.02f);
    JAGE_CHECK(resumed < 1e-4f);
    JAGE_CHECK(drift < 0.001f);
}

// The warps and the lock write no component: a world that is presented hashes as one that is not.
JAGE_TEST(locomotion, the_warps_leave_the_world_hash_alone) {
    auto build = [](Walker& w) {
        w.add<an::CapsuleMotion>().animation_velocity = {0, 0, kClipSpeed};
        (void)w.add<an::StrideWarp>();
        (void)w.add<an::OrientationWarp>();
        (void)w.add<an::FootLock>();
    };
    Walker shown;
    build(shown);
    for (int k = 0; k < 90; ++k) shown.step({0.4f, 0, kClipSpeed});
    const std::uint64_t presented = ecs::world_hash(shown.world);
    Walker ticked;
    build(ticked);
    for (int k = 0; k < 90; ++k) {
        ticked.position = an::add(ticked.position, an::mul(an::Vec3{0.4f, 0, kClipSpeed}, kStep));
        ticked.world.get<sc::Transform>(ticked.entity)->position = ticked.position;
        ticked.world.get<sc::LocalToWorld>(ticked.entity)->value = sc::Mat4::translation(ticked.position.x, ticked.position.y, ticked.position.z);
        ticked.world.get<an::CapsuleMotion>(ticked.entity)->velocity = {0.4f, 0, kClipSpeed};
        an::tick_world(ticked.world, static_cast<double>(kStep));
    }
    JAGE_CHECK(presented == ecs::world_hash(ticked.world));
}

namespace {
void register_distance(std::string marker, float at) {
    an::reset_system();
    an::link_animation_components();
    an::Avatar avatar;
    avatar.skeleton = biped();
    an::register_avatar(kAvatar, avatar);
    an::Clip clip = walk_clip(avatar.skeleton, {true, false, true, false});
    clip.settings.loop = false;
    clip.markers.push_back({at, marker});
    if (at > 0.1f) clip.events.push_back({0.01f, "past", 0, 0, {}});
    clip.events.push_back({at, "arrived", 0, 0, {}});
    for (auto& f : clip.motion) {
        const float t = f.position.z / kClipSpeed;
        if (marker == "landing") f.position.y = 2.0f - 2.0f * t;
        if (marker == "pivot") f.position.z = 0.5f - std::abs(t - 0.5f);
    }
    an::register_clip(kClip, clip);
    an::Graph g = walk_graph(kClip, 0);
    g.layers[0].states[0].distance = marker;
    an::register_graph(kGraph, g);
}

ecs::Entity character(ecs::World& w) {
    auto e = w.create<an::Animator, sc::Transform, sc::LocalToWorld, an::CapsuleMotion, an::DistanceMatch, an::StrideWarp, an::FootLock>();
    auto& a = *w.get<an::Animator>(e);
    a.graph.id = kGraph;
    a.avatar.id = kAvatar;
    a.apply_root_motion = true;
    a.root_motion_mode = an::RootMotionMode::Expose;
    w.get<an::FootLock>(e)->source = an::FootContactSource::Markers;
    return e;
}

float phase(ecs::World& w, ecs::Entity e) {
    return static_cast<float>(jage::core::normalized(w.get<an::AnimatorState>(e)->layers[0].time));
}
}  // namespace

JAGE_TEST(distance, braking_from_a_run_lands_on_the_prediction_and_holds_the_planted_foot) {
    register_distance("stop", 0.8f);
    for (const float braking : {7.5f, 10.0f, 15.0f}) {
        ecs::World w;
        const auto e = character(w);
        w.get<an::DistanceMatch>(e)->braking = braking;
        const float endpoint = 4.5f / braking;
        an::Vec3 anchor{};
        int planted_frames = 0, arrivals = 0;
        float slide = 0, error = 0, clock_error = 0, travel = 0;
        const auto rig = biped();
        const int steps = static_cast<int>(std::round(3.0f / braking * 60));
        for (int i = 0; i <= steps; ++i) {
            const float t = i == steps ? 3.0f / braking : static_cast<float>(i) / 60;
            const float z = (3.0f - 0.5f * braking * t) * t;
            const float speed = i == steps ? 0 : 3.0f - braking * t;
            w.get<sc::Transform>(e)->position.z = z;
            w.get<sc::LocalToWorld>(e)->value = sc::Mat4::translation(0, 0, z);
            w.get<an::CapsuleMotion>(e)->velocity.z = speed;
            an::tick_world(w, 1.0 / 60);
            an::present_world(w, 1, kStep);
            const auto& match = *w.get<an::DistanceMatch>(e);
            error = std::max(error, static_cast<float>(std::abs(match.point.z - static_cast<double>(endpoint))));
            clock_error = std::max(clock_error, std::abs(phase(w, e) - (0.8f - (endpoint - z) / kClipSpeed)));
            travel += w.get<an::RootMotion>(e)->delta_position.z;
            arrivals += static_cast<int>(w.get<an::AnimationEvents>(e)->events.size());
            if (endpoint - z > 0.3f * kClipSpeed) continue;
            an::Pose model;
            rig.to_model(an::last_pose(w, e), model);
            const an::Vec3 foot = an::add(model[11].t, {0, 0, z});
            if (planted_frames++ == 0) anchor = foot;
            slide = std::max(slide, an::length(an::sub(foot, anchor)));
        }
        std::printf("    braking %.1f, end %.6f m, prediction error %.6f mm, slide %.6f mm over %d frames, phase error %.7f, root %.6f m, events %d\n",
                    static_cast<double>(braking), static_cast<double>(endpoint), 1000.0 * static_cast<double>(error), 1000.0 * static_cast<double>(slide), planted_frames,
                    static_cast<double>(clock_error), static_cast<double>(travel), arrivals);
        JAGE_CHECK(error < 1e-5f && clock_error < 1e-5f && arrivals == 1);
        JAGE_CHECK(planted_frames >= 8 && slide < 0.001f);
        JAGE_CHECK(std::abs(travel - endpoint) < 1e-5f);
        an::forget_world(w);
    }
}

JAGE_TEST(distance, a_braking_client_replays_three_ticks_at_every_stop_prediction) {
    namespace repl = jage::replication;
    register_distance("stop", 0.8f);
    ecs::World server, client;
    const auto actor = character(server), owner = character(client);
    auto motor = [](ecs::World& w, ecs::Entity e, int i) {
        // Braking from 3 m/s at 7.2 m/s squared puts every step on the transform's millimetre grid.
        w.get<sc::Transform>(e)->position.z = static_cast<float>(i * (50 - i)) / 1000.0f;
        w.get<an::CapsuleMotion>(e)->velocity.z = static_cast<float>(25 - i) * 0.12f;
    };
    server.get<an::DistanceMatch>(actor)->braking = client.get<an::DistanceMatch>(owner)->braking = 7.2f;
    motor(server, actor, 0);
    motor(client, owner, 0);
    auto step = [&](ecs::World& w, ecs::Entity e, int i) {
        an::tick_world(w, 1.0 / 60);
        if (i < 25) motor(w, e, i + 1);
    };
    const ecs::TypeId types[] = {ecs::type_id<sc::Transform>(), ecs::type_id<an::CapsuleMotion>(), ecs::type_id<an::AnimatorState>(), ecs::type_id<an::DistanceMatch>()};
    struct Frame {
        std::vector<std::uint8_t> image;
        std::uint64_t hash;
        an::LoopTime time;
    };
    std::vector<Frame> history;
    int rollbacks = 0, clocks = 0, event_ticks = 0, hashes = 0;
    for (int i = 0; i <= 25; ++i) {
        step(server, actor, i);
        auto& frame = history.emplace_back();
        for (const auto type : types) {
            if (const auto* p = repl::replicated_program(type)) repl::capture(*p, server.get_read(actor, type), frame.image);
        }
        frame.hash = ecs::world_hash(server);
        frame.time = server.get_read<an::AnimatorState>(actor)->layers[0].time;
        step(client, owner, i);
        if (i < 3) continue;
        const auto* image = history[static_cast<std::size_t>(i - 3)].image.data();
        for (const auto type : types) {
            if (const auto* p = repl::replicated_program(type)) {
                repl::restore(*p, image, client.get(owner, type));
                image += repl::image_size(*p, image);
            }
        }
        ++rollbacks;
        for (int j = i - 2; j <= i; ++j) {
            step(client, owner, j);
            const auto& expected = history[static_cast<std::size_t>(j)];
            if (client.get_read<an::AnimatorState>(owner)->layers[0].time == expected.time) ++clocks;
            if (client.get_read<an::AnimationEvents>(owner)->tick == static_cast<std::uint32_t>(j + 1)) ++event_ticks;
            if (ecs::world_hash(client) == expected.hash) ++hashes;
        }
    }
    std::printf("    %d rollbacks, %d replayed steps, %d matching clocks, %d matching event ticks, %d equal world hashes\n", rollbacks, 3 * rollbacks, clocks, event_ticks, hashes);
    JAGE_CHECK(rollbacks == 23 && clocks == 3 * rollbacks);
    JAGE_CHECK(event_ticks == 3 * rollbacks);
    JAGE_CHECK(hashes == 3 * rollbacks);
    JAGE_CHECK(phase(client, owner) == 0.8f && client.get_read<an::AnimationEvents>(owner)->events.size() == 1);
    an::forget_world(server);
    an::forget_world(client);
}

JAGE_TEST(distance, a_start_uses_travel_since_an_off_frame_marker) {
    register_distance("start", 0.123f);
    ecs::World w;
    const auto e = character(w);
    an::tick_world(w, 1.0 / 60);
    JAGE_CHECK(std::abs(phase(w, e) - 0.123f) < 1e-6f);
    w.get<an::DistanceMatch>(e)->start_distance = kClipSpeed * 0.2f;
    JAGE_CHECK(an::step_animator(w, e, 1.0 / 60));
    JAGE_CHECK(std::abs(phase(w, e) - 0.323f) < 1e-6f);
    w.get<an::DistanceMatch>(e)->start_distance = 100;
    an::tick_world(w, 1.0 / 60);
    JAGE_CHECK(phase(w, e) == 1);
}

JAGE_TEST(distance, a_fall_matches_height_and_predicts_touchdown) {
    register_distance("landing", 0.75f);
    ecs::World w;
    const auto e = character(w);
    w.get<an::DistanceMatch>(e)->gravity = 10;
    w.get<an::DistanceMatch>(e)->ground_height = 0.6f;
    w.get<sc::Transform>(e)->position = {1, 2.6f, 0};
    w.get<an::CapsuleMotion>(e)->velocity = {0, -2, 4};
    an::tick_world(w, 1.0 / 60);
    const auto& m = *w.get<an::DistanceMatch>(e);
    JAGE_CHECK(std::abs(phase(w, e) - 0.45f) < 1e-6f);
    const double dx = m.point.x - 1.0, dy = m.point.y - 2.0, dz = m.point.z - 0.8;
    JAGE_CHECK(std::sqrt(dx * dx + dy * dy + dz * dz) < 1e-6 && std::abs(m.seconds - 0.2f) < 1e-6f);
    w.get<sc::Transform>(e)->position = {1, 2, 0.8f};
    w.get<an::DistanceMatch>(e)->ground_height = 0;
    an::tick_world(w, 1.0 / 60);
    JAGE_CHECK(phase(w, e) == 0.75f && w.get<an::AnimationEvents>(e)->events.size() == 1);
}

JAGE_TEST(distance, pivot_changes_sign_as_the_capsule_reverses) {
    register_distance("pivot", 0.5f);
    ecs::World w;
    const auto e = character(w);
    w.get<an::DistanceMatch>(e)->turn_acceleration.z = -8;
    for (float v : {2.0f, 0.0f, -2.0f}) {
        w.get<an::CapsuleMotion>(e)->velocity.z = v;
        w.get<sc::Transform>(e)->position.z = -v * v / 16;
        an::tick_world(w, 1.0 / 60);
        JAGE_CHECK(std::abs(phase(w, e) - (0.5f - v * 0.125f)) < 1e-5f);
        JAGE_CHECK(std::abs(w.get<an::DistanceMatch>(e)->point.z) < 1e-6);
    }
}

JAGE_TEST(distance, stop_pivot_and_landing_across_a_floating_origin_move_end_where_unshifted_twins_end) {
    struct ModeCase { const char* mode; float marker; int steps; int shift_at; };
    const ModeCase modes[] = {
        {"stop", 0.8f, 25, 10},
        {"pivot", 0.5f, 30, 6},
        {"pivot", 0.5f, 30, 18},
        {"landing", 0.75f, 12, 6},
    };
    const auto dist3 = [](const jage::schema::Vec3d& a, const jage::schema::Vec3d& b) {
        const double dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    };
    for (const ModeCase& mc : modes) {
        register_distance(mc.mode, mc.marker);
        for (const sc::WorldSpace space : {sc::WorldSpace::Flat, sc::WorldSpace::Geodetic}) {
            const jage::core::Vec3d start = space == sc::WorldSpace::Geodetic
                ? jage::core::Vec3d{6378137.0, 0.0, 0.0}
                : jage::core::Vec3d{700000.0, 20.0, 400000.0};
            const jage::core::Vec3d shifted = space == sc::WorldSpace::Geodetic
                ? jage::core::Vec3d{6378137.0, 1000.0, 1000.0}
                : jage::core::Vec3d{701000.0, 35.0, 399000.0};
            sc::SceneOrigin first;
            first.ecef = start;
            first.space = space;
            struct Trace {
                std::vector<float> phases, metres;
                std::vector<bool> leaving;
                std::vector<jage::schema::Vec3d> points;
                float root_z = 0;
            };
            Trace traces[2];
            for (const int moved : {0, 1}) {
                ecs::World w;
                const auto origin_e = w.create<sc::SceneOrigin>();
                w.get<sc::SceneOrigin>(origin_e)->ecef = start;
                w.get<sc::SceneOrigin>(origin_e)->space = space;
                sc::OriginWatch watch(w);
                (void)watch.moved();
                const auto e = character(w);
                (void)w.add(e, ecs::type_id<sc::WorldPosition>());
                auto& dm = *w.get<an::DistanceMatch>(e);
                dm.braking = 7.2f;
                dm.gravity = 10.0f;
                bool has_shifted = false;
                auto& tr = traces[moved];
                for (int k = 0; k <= mc.steps; ++k) {
                    if (moved && k == mc.shift_at) {
                        w.get<sc::SceneOrigin>(origin_e)->ecef = shifted;
                        (void)watch.moved();
                        has_shifted = true;
                    }
                    an::Vec3 p0{}, v0{}, a0{};
                    const float t = static_cast<float>(k) / 60.0f;
                    if (std::string_view(mc.mode) == "stop") {
                        const float z = (3.0f - 0.5f * 7.2f * t) * t;
                        p0 = {0, 0, z};
                        v0 = {0, 0, std::max(0.0f, 3.0f - 7.2f * t)};
                    } else if (std::string_view(mc.mode) == "pivot") {
                        const float v = 2.0f - 8.0f * t;
                        p0 = {0, 0, (2.0f - 4.0f * t) * t};
                        v0 = {0, 0, v};
                        a0 = {0, 0, -8.0f};
                    } else {
                        const float y = std::max(2.0f, 2.6f - 2.0f * t - 5.0f * t * t);
                        p0 = {1.0f, y, 4.0f * t};
                        v0 = {0, y > 2.0f ? (-2.0f - 10.0f * t) : 0.0f, 4.0f};
                        w.get<an::DistanceMatch>(e)->ground_height = std::max(0.0f, y - 2.0f);
                    }
                    w.get<sc::WorldPosition>(e)->ecef = sc::to_world(first, p0);
                    sc::sync_world_transforms(w);
                    w.get<an::CapsuleMotion>(e)->velocity = has_shifted ? watch.map_direction(v0) : v0;
                    if (std::string_view(mc.mode) == "pivot") {
                        w.get<an::DistanceMatch>(e)->turn_acceleration = has_shifted ? watch.map_direction(a0) : a0;
                    }
                    an::tick_world(w, 1.0 / 60.0);
                    const auto& m = *w.get_read<an::DistanceMatch>(e);
                    tr.phases.push_back(phase(w, e));
                    tr.metres.push_back(m.metres);
                    tr.leaving.push_back(m.leaving);
                    tr.points.push_back(m.point);
                    tr.root_z += w.get_read<an::RootMotion>(e)->delta_position.z;
                }
                an::forget_world(w);
            }
            float max_phase = 0, max_metres = 0;
            double max_point = 0;
            bool leaving_same = true;
            for (std::size_t i = 0; i < traces[0].phases.size(); ++i) {
                max_phase = std::max(max_phase, std::abs(traces[0].phases[i] - traces[1].phases[i]));
                max_metres = std::max(max_metres, std::abs(traces[0].metres[i] - traces[1].metres[i]));
                max_point = std::max(max_point, dist3(traces[0].points[i], traces[1].points[i]));
                leaving_same = leaving_same && traces[0].leaving[i] == traces[1].leaving[i];
            }
            const float root_diff = std::abs(traces[0].root_z - traces[1].root_z);
            std::printf("    %-7s shift@%2d %-8s: phase diff %.6f, metres diff %.5f m, point diff %.4f mm, root diff %.5f m, leaving %d->%d\n",
                        mc.mode, mc.shift_at, space == sc::WorldSpace::Flat ? "flat" : "geodetic",
                        static_cast<double>(max_phase), static_cast<double>(max_metres), max_point * 1000.0,
                        static_cast<double>(root_diff), traces[1].leaving.front() ? 1 : 0, traces[1].leaving.back() ? 1 : 0);
            JAGE_CHECK(leaving_same && max_phase < 1e-4f && max_metres < 1e-3f && max_point < 0.005 && root_diff < 1e-3f);
            if (std::string_view(mc.mode) == "pivot") JAGE_CHECK(!traces[1].leaving.front() && traces[1].leaving.back());
        }
    }
}

// The state begins a tick or two before the motor brakes, while the velocity still drifts along the way.
JAGE_TEST(distance, a_pivot_entered_before_the_brake_is_matched_once_it_begins) {
    register_distance("pivot", 0.5f);
    ecs::World w;
    const auto e = character(w);
    w.get<an::CapsuleMotion>(e)->velocity.z = 2;
    w.get<sc::Transform>(e)->position.z = -0.25f;
    for (const float drift : {0.1f, 0.0f, 0.1f}) {
        w.get<an::DistanceMatch>(e)->turn_acceleration.z = drift;
        an::tick_world(w, 1.0 / 60);
        JAGE_CHECK(w.get<an::DistanceMatch>(e)->state == -1 && !w.get<an::DistanceMatch>(e)->leaving && w.get<an::DistanceMatch>(e)->sample_time == 0);
    }
    w.get<an::DistanceMatch>(e)->turn_acceleration.z = -8;
    for (float v : {2.0f, 0.0f, -2.0f}) {
        w.get<an::CapsuleMotion>(e)->velocity.z = v;
        w.get<sc::Transform>(e)->position.z = -v * v / 16;
        an::tick_world(w, 1.0 / 60);
        JAGE_CHECK(std::abs(phase(w, e) - (0.5f - v * 0.125f)) < 1e-5f);
    }
    // disabled: no time of a turn that is over is left for a game that waits on it
    JAGE_CHECK(w.get<an::DistanceMatch>(e)->sample_time > 0);
    w.get<an::DistanceMatch>(e)->enabled = false;
    an::tick_world(w, 1.0 / 60);
    JAGE_CHECK(w.get<an::DistanceMatch>(e)->state == -1 && w.get<an::DistanceMatch>(e)->sample_time == 0);
}

JAGE_TEST(distance, matched_clocks_and_poses_agree_on_one_and_eight_workers) {
    register_distance("stop", 0.8f);
    auto run = [](unsigned workers) {
        jage::jobs::start(workers);
        ecs::World w;
        std::vector<ecs::Entity> actors;
        for (int i = 0; i < 64; ++i) actors.push_back(character(w));
        std::vector<std::uint64_t> hashes;
        for (int i = 0; i < 12; ++i) {
            for (const auto e : actors) w.get<an::CapsuleMotion>(e)->velocity.z = 2.0f - static_cast<float>(i) * 0.1f;
            an::tick_world(w, 1.0 / 60);
            hashes.push_back(ecs::world_hash(w));
            an::present_world(w, 1, kStep);
            JAGE_CHECK(hashes.back() == ecs::world_hash(w));
            for (const auto e : actors) {
                const auto pose = an::last_pose(w, e);
                hashes.push_back(jage::core::fnv1a64({reinterpret_cast<const char*>(pose.data()), pose.size() * sizeof(an::Bone)}));
            }
        }
        JAGE_CHECK(std::abs(phase(w, actors.back()) - (0.8f - 0.81f / (16 * kClipSpeed))) < 1e-5f);
        an::forget_world(w);
        jage::jobs::stop();
        return hashes;
    };
    const auto serial = run(1);
    JAGE_CHECK(serial == run(8));
    std::printf("    one vs eight workers: %zu world and pose hashes\n", serial.size());
}

JAGE_TEST(distance, clip_inspection_and_graph_round_trip_keep_the_distance_marker) {
    auto g = walk_graph(kClip, 0);
    g.layers[0].states[0].distance = "pivot";
    an::Graph back;
    std::vector<std::string> issues;
    JAGE_CHECK(an::graph_from_json(an::graph_to_json(g), back, issues));
    JAGE_CHECK(issues.empty() && back.layers[0].states[0].distance == "pivot");
    const auto summary = an::clip_summary(walk_clip(biped(), {true, false, true, false}));
    const auto* curves = summary.find("distance_curves");
    JAGE_CHECK(curves != nullptr && curves->as_array().size() == 4);
}

JAGE_TEST(distance, entry_skips_elapsed_events_and_a_revised_stop_cannot_replay_them) {
    register_distance("stop", 0.8f);
    ecs::World w;
    const auto e = character(w);
    auto step = [&](float metres) {
        auto& m = *w.get<an::DistanceMatch>(e);
        m.use_distance = true;
        m.distance = metres;
        an::tick_world(w, 1.0 / 60);
        return w.get<an::AnimationEvents>(e)->events.size();
    };
    JAGE_CHECK(step(-0.2f) == 0 && phase(w, e) > 0.5f);
    JAGE_CHECK(step(0) == 1);
    JAGE_CHECK(step(-0.3f) == 0 && phase(w, e) == 0.8f);
    JAGE_CHECK(step(0) == 0);
}

JAGE_TEST(distance, motion_table_survives_the_cache_and_invalid_inputs_do_not_drive_the_clock) {
    auto clip = walk_clip(biped(), {true, false, true, false});
    clip.settings.loop = false;
    clip.markers.push_back({0.815f, "stop"});
    an::Clip cached;
    JAGE_CHECK(an::deserialize_clip(an::serialize_clip(clip), cached));
    std::string error;
    const auto stop = an::distance_curve(cached, "stop", error);
    JAGE_CHECK(error.empty() && stop.sample(0) == 0.815f && stop.sample(-100) == 0);
    JAGE_CHECK(std::abs(stop.sample(-0.2f * kClipSpeed) - 0.615f) < 1e-5f);
    JAGE_CHECK(an::distance_curve(cached, "landing", error).keys.empty() && !error.empty());
    an::Clip turn;
    turn.duration = 1;
    turn.motion = {{{}, {}}, {{0, 0, 1}, {}}, {{0, 0, 1}, {}}, {{0, 0, -1}, {}}};
    const auto pivot = an::distance_curve(turn, "pivot", error);
    JAGE_CHECK(error.empty() && std::abs(pivot.sample(0) - 2.0f / 3) < 1e-6f);
    JAGE_CHECK(std::abs(pivot.sample(1) - 5.0f / 6) < 1e-6f);
    cached.markers.push_back({0.4f, "stop"});
    JAGE_CHECK(an::distance_curve(cached, "stop", error).keys.empty() && !error.empty());
    an::DistanceMatch input;
    an::DistancePrediction result;
    input.braking = 0;
    JAGE_CHECK(!an::predict_distance("stop", input, {}, {0, 0, 1}, result));
    JAGE_CHECK(!an::predict_distance("pivot", input, {}, {0, 0, 1}, result));
    input.gravity = -1;
    JAGE_CHECK(!an::predict_distance("landing", input, {}, {}, result));
    auto graph = walk_graph(kClip, 0);
    graph.layers[0].states[0].distance = "stop";
    clip.settings.loop = true;
    const an::Clip* clips[] = {&clip};
    const auto def = an::build_definition(graph, kGraph, biped(), clips, {});
    JAGE_CHECK(!def->issues.empty());
    an::AnimatorState state;
    an::TickResult tick;
    an::DistanceMatch m;
    an::tick(*def, state, 0.125, true, tick, nullptr, false, {&m, {}, {}, 0.125f});
    JAGE_CHECK(m.state == -1 && jage::core::normalized(state.layers[0].time) == 0.125);
}

JAGE_TEST(distance, a_fade_enters_at_the_matched_phase_and_blends_only_the_played_span) {
    const auto rig = biped();
    auto clip = walk_clip(rig, {true, false, true, false});
    clip.settings.loop = false;
    clip.events.push_back({0.125f, "past", 0, 0, {}});
    const auto idle = idle_clip(rig);
    auto graph = walk_graph(kClip, kIdle);
    graph.layers[0].states[1].distance = "start";
    const an::Clip* clips[] = {&idle, &clip};
    const auto def = an::build_definition(graph, kGraph, rig, clips, {});
    an::AnimatorState state;
    an::reset(*def, state);
    JAGE_CHECK(an::cross_fade(*def, state, 0, "Walk", 0.25f, true));
    an::TickResult result;
    an::DistanceMatch m;
    m.start_distance = kClipSpeed * 0.5f;
    an::tick(*def, state, 0.125, true, result, nullptr, false, {&m, {}, {}, 0.125f});
    const auto& layer = state.layers[0];
    JAGE_CHECK(m.state == 1 && result.events.empty() && result.root.position.z == 0);
    std::printf("    matched fade entry velocity %.6f m/s\n", static_cast<double>(an::length(m.clip_velocity)));
    JAGE_CHECK(an::length(m.clip_velocity) == 0);
    JAGE_CHECK(std::abs(jage::core::normalized(layer.previous_next_time) - 0.5) < 1e-5);
    m.start_distance = kClipSpeed * 0.75f;
    an::tick(*def, state, 0.125, true, result, nullptr, false, {&m, {}, {}, 0.125f});
    JAGE_CHECK(layer.state == 1 && std::abs(jage::core::normalized(layer.time) - 0.75) < 1e-5);
    JAGE_CHECK(std::abs(m.clip_velocity.z - 2 * kClipSpeed) < 1e-5f);
}

JAGE_TEST(lod, a_postponed_walker_keeps_its_foot_lock_and_turn_rate) {
    Walker walker;
    walker.add<an::CapsuleMotion>().animation_velocity = {0, 0, kClipSpeed};
    walker.add<an::FootLock>();
    walker.add<an::OrientationWarp>().rate = 60;
    walker.add<an::AnimationLod>().cost_us = 10;
    auto& w = walker.world;
    const auto settings = w.create<an::AnimationBudget>();
    const auto rival = w.create<an::Animator, an::AnimationLod, sc::Transform>();
    *w.get<an::Animator>(rival) = *w.get_read<an::Animator>(walker.entity);
    w.get<an::AnimationLod>(rival)->cost_us = 10;
    w.get<an::AnimationLod>(rival)->priority = 2;
    walker.step({0, 0, kClipSpeed});
    const auto planted = walker.foot_world(0);
    w.get<an::AnimationBudget>(settings)->frame_us = 10;
    walker.step({kClipSpeed, 0, 0});
    JAGE_CHECK(an::stats().postponed == 1);
    w.get<an::AnimationLod>(rival)->priority = 0;
    walker.step({kClipSpeed, 0, 0});
    w.get<an::AnimationBudget>(settings)->frame_us = 20;
    walker.step({kClipSpeed, 0, 0});
    const float slide = an::length(an::sub(walker.foot_world(0), planted));
    const auto facing = an::qrotate(walker.model()[1].r, {0, 0, 1});
    std::printf("    foot slide %.4f mm, hips x %.6f\n", static_cast<double>(slide) * 1000, static_cast<double>(facing.x));
    JAGE_CHECK(slide < 0.001f);
    JAGE_CHECK(facing.x > 0.05f && facing.x < 0.055f);
}

JAGE_TEST(lod, reduced_springs_integrate_the_elapsed_substeps) {
    Walker walker({.idle = true});
    an::Avatar avatar;
    avatar.skeleton = walker.rig;
    avatar.skeleton.rest[3].t.x = 0.1f;
    an::register_avatar(kAvatar, avatar);
    auto& w = walker.world;
    const auto settings = w.create<an::AnimationBudget>();
    const auto reference = w.create<an::Animator, an::SpringChains, sc::Transform>();
    *w.get<an::Animator>(reference) = *w.get_read<an::Animator>(walker.entity);
    w.get<an::AnimationBudget>(settings)->local_player.id = reference.id();
    walker.add<an::AnimationLod>().close.period = 3;
    an::SpringChain chain;
    chain.root = jage::schema::intern("Spine");
    chain.gravity = 10;
    chain.stiffness = 0.05f;
    chain.damping = 0.05f;
    walker.add<an::SpringChains>().chains.push_back(chain);
    w.get<an::SpringChains>(reference)->chains.push_back(chain);
    an::Pose expected;
    float worst = 0;
    int compared = 0, skipped = 0;
    for (int i = 0; i < 18; ++i) {
        walker.step({});
        if (an::stats().evaluated == 2) {
            expected = an::last_pose(w, reference);
            skipped = 0;
        } else if (++skipped == 2 && i > 5 && an::stats().interpolated == 1) {
            const auto pose = an::last_pose(w, walker.entity);
            const auto delta = an::qmul(pose[2].r, an::qconj(expected[2].r));
            worst = std::max(worst, std::abs(delta.z));
            ++compared;
        }
    }
    std::printf("    spring endpoint error %.7f over %d samples\n", static_cast<double>(worst), compared);
    JAGE_CHECK(compared >= 3 && worst < 0.0001f);
}

JAGE_TEST(lod, an_origin_shift_keeps_the_pose_pair) {
    Walker walker;
    auto& w = walker.world;
    const auto origin = w.create<sc::SceneOrigin>();
    w.get<sc::SceneOrigin>(origin)->ecef = {6378137, 0, 0};
    (void)w.create<an::AnimationBudget>();
    walker.add<an::AnimationLod>().close.period = 3;
    walker.step({});
    for (int i = 0; i < 3; ++i) {
        walker.step({});
        if (an::stats().evaluated) break;
    }
    w.get<sc::SceneOrigin>(origin)->ecef.x += 10;
    walker.position.y -= 10;
    walker.step({});
    JAGE_CHECK(an::stats().evaluated == 0 && an::stats().interpolated == 1);
}

JAGE_TEST(lod, a_teleport_on_consecutive_frames_resets_the_turn_limit) {
    Walker walker;
    (void)walker.world.create<an::AnimationBudget>();
    walker.add<an::CapsuleMotion>().animation_velocity = {0, 0, kClipSpeed};
    walker.add<an::OrientationWarp>().rate = 60;
    walker.step({0, 0, kClipSpeed});
    walker.position.x += 10;
    walker.step({kClipSpeed, 0, 0});
    const auto facing = an::qrotate(walker.model()[1].r, {0, 0, 1});
    JAGE_CHECK(facing.x > 0.99f);
}

// animation::foot_contacts gives the contacts the pose stage plants on: FootLock's fields in Curves mode, the clips' markers in Markers
// mode; each foot rises above 0.5 once per plant of the walk, and an entity without a FootLock has none.
JAGE_TEST(locomotion, foot_contacts_rise_once_per_plant_from_the_curves_and_the_markers) {
    for (const an::FootContactSource source : {an::FootContactSource::Curves, an::FootContactSource::Markers}) {
        Walker w;
        std::array<float, 2> none{};
        JAGE_CHECK(!an::foot_contacts(w.world, w.entity, none));
        w.add<an::FootLock>().source = source;
        const an::Vec3 velocity{0, 0, kClipSpeed};
        int rises[2] = {0, 0}, plants[2] = {0, 0};
        float last[2] = {0, 0};
        bool was[2] = {false, false};
        for (int k = 0; k < 2 * kRate; ++k) {
            w.step(velocity);
            std::array<float, 2> c{};
            JAGE_CHECK(an::foot_contacts(w.world, w.entity, c));
            for (int side = 0; side < 2; ++side) {
                if (c[static_cast<std::size_t>(side)] > 0.5f && last[side] <= 0.5f) ++rises[side];
                last[side] = c[static_cast<std::size_t>(side)];
                const bool down = planted(w.phase(), side);
                if (down && !was[side]) ++plants[side];
                was[side] = down;
            }
        }
        std::printf("    %s: rises %d and %d, plants %d and %d\n", source == an::FootContactSource::Curves ? "curves" : "markers", rises[0], rises[1], plants[0], plants[1]);
        JAGE_CHECK(rises[0] == plants[0] && rises[1] == plants[1] && plants[0] >= 2 && plants[1] >= 2);
    }
}

namespace {
std::uint64_t face_world(unsigned workers, bool elbow) {
    an::reset_system();
    an::link_animation_components();
    jage::jobs::start(workers);
    auto rig = biped();
    rig.names.back() = "Elbow";
    an::Avatar avatar;
    avatar.skeleton = rig;
    an::register_avatar(kAvatar, avatar);
    auto clip = [&](float end) {
        an::ClipSource src;
        src.duration = 1;
        src.sample_rate = 60;
        auto& pc = src.properties.emplace_back();
        pc.path = ":BlendShapes.Smile";
        pc.curve.keys = {{0, 0, end, end, false}, {1, end, end, end, false}};
        auto& bc = src.bones.emplace_back();
        bc.bone = "Elbow";
        bc.has_r = true;
        for (int c = 0; c < 4; ++c) {
            bc.r[c].keys = {{0, c == 3 ? 1.0f : 0.0f, 0, 0, false}, {1, c == 3 || c == 0 ? 0.70710678f : 0.0f, 0, 0, false}};
        }
        return an::compress(src, an::Compression{}, &rig);
    };
    an::register_clip(kClip, clip(1));
    an::register_clip(kIdle, clip(0));
    auto g = walk_graph(kClip, 0);
    g.parameters[1].default_value = 0.25f;
    g.parameters.push_back({":BlendShapes.Blink", an::ParameterType::Float, 0.8f});
    g.motions.push_back(walk_graph(kIdle, 0).motions.front());
    auto& tree = g.motions.emplace_back();
    tree.parameter = "Speed";
    tree.param = 1;
    tree.children.resize(2);
    tree.children[1].motion = 1;
    tree.children[1].threshold = 1;
    g.layers[0].states[0].motion = 2;
    auto top = g.layers.front();
    top.name = "Expression";
    top.weight = 0.25f;
    top.states.front().motion = 0;
    g.layers.push_back(std::move(top));
    an::register_graph(kGraph, g);
    ecs::World world;
    ecs::Entity e;
    for (int i = 0; i < 64; ++i) {
        e = world.create<an::Animator, an::BlendShapes, sc::Transform, sc::LocalToWorld>();
        world.get<an::Animator>(e)->graph.id = kGraph;
        world.get<an::Animator>(e)->avatar.id = kAvatar;
        world.get<an::BlendShapes>(e)->drivers.push_back({jage::schema::intern("Fold"), jage::schema::intern("Elbow"), 0, 90});
    }
    for (int i = 0; i < 30; ++i) an::tick_world(world, 1.0 / 60);
    const auto hash = ecs::world_hash(world);
    an::present_world(world, 1, kStep);
    JAGE_CHECK(hash == ecs::world_hash(world));
    const auto read = [&](std::string_view name) { return an::shape_weight(world, e, name, 0); };
    if (elbow) {
        JAGE_CHECK(std::abs(read("Fold") - 0.5f) < 0.025f);
    } else {
        JAGE_CHECK(std::abs(read("Smile") - 0.40625f) < 0.002f);
        JAGE_CHECK(std::abs(read("Blink") - 0.8f) < 0.002f);
        an::set_shape_weight(*world.get<an::BlendShapes>(e), "Smile", 0.9f);
        JAGE_CHECK(read("Smile") == 0.9f);
    }
    jage::jobs::stop();
    return hash ^ std::bit_cast<std::uint32_t>(read("Fold"));
}
jage::audio::VoiceHandle playing_line{};
}  // namespace

JAGE_TEST(system, shape_curves_blend_with_graph_parameters_and_gameplay) {
    const auto one = face_world(1, false);
    JAGE_CHECK(one == face_world(8, false));
    for (const char* path : {JAGE_ASSETS_MODEL_FIXTURES "/face.gltf", JAGE_ASSETS_MODEL_FIXTURES "/face.fbx"}) {
        std::vector<an::Clip> clips;
        std::string error;
        JAGE_CHECK(an::clips_of(path, clips, nullptr, error));
        if (clips.empty()) { JAGE_CHECK(false); continue; }
        const auto& clip = clips.front();
        JAGE_CHECK(!clip.properties.empty() && clip.properties.front().path == ":BlendShapes.Smile");
        an::reset_system();
        an::register_clip(kClip, clip);
        an::register_graph(kGraph, walk_graph(kClip, 0));
        ecs::World w;
        const auto e = w.create<an::Animator>();
        w.get<an::Animator>(e)->graph.id = kGraph;
        an::tick_world(w, 0.5);
        JAGE_CHECK(std::abs(an::shape_weight(w, e, "Smile") - 0.5f) < 0.002f);
    }
}

JAGE_TEST(system, elbow_shape_follows_local_rotation_after_pose) {
    const auto one = face_world(1, true);
    JAGE_CHECK(one == face_world(8, true));
}

JAGE_TEST(system, a_bent_arm_folds_the_body_and_the_sleeve_worn_over_it) {
    an::reset_system();
    an::link_animation_components();
    an::Avatar avatar;
    avatar.skeleton = biped();
    avatar.skeleton.names.back() = "Elbow";
    an::register_avatar(kAvatar, avatar);
    an::ClipSource src;
    src.duration = 1;
    auto& bend = src.bones.emplace_back();
    bend.bone = "Elbow";
    bend.has_r = true;
    for (int c = 0; c < 4; ++c) bend.r[c].keys = {{0, c == 0 ? 0.5f : c == 3 ? 0.8660254f : 0.0f, 0, 0, false}};
    an::register_clip(kClip, an::compress(src, an::Compression{}, &avatar.skeleton));
    an::register_graph(kGraph, walk_graph(kClip, 0));
    ecs::World world;
    const auto body = world.create<an::Animator, an::BlendShapes, sc::Transform, sc::LocalToWorld>();
    world.get<an::Animator>(body)->graph.id = kGraph;
    world.get<an::Animator>(body)->avatar.id = kAvatar;
    const auto name = [](std::string_view text) { return jage::schema::intern(text); };
    world.get<an::BlendShapes>(body)->drivers.push_back({name("ElbowFold"), name("Elbow"), 0, 120});
    const auto sleeve = world.create<an::BlendShapes, sc::Transform, sc::LocalToWorld>();
    JAGE_CHECK(ecs::set_parent(world, sleeve, body));
    world.get<an::BlendShapes>(sleeve)->drivers.push_back({name("SleeveFold"), name("Elbow"), 30, 90});
    an::tick_world(world, 1.0 / 60);
    an::present_world(world, 1, kStep);
    const float skin = an::shape_weight(world, body, "ElbowFold"), cloth = an::shape_weight(world, sleeve, "SleeveFold"), worn = an::shape_weight(world, sleeve, "ElbowFold");
    std::printf("    60 degrees at the elbow: body %.4f, sleeve %.4f, body's shape on the sleeve %.4f\n", static_cast<double>(skin), static_cast<double>(cloth), static_cast<double>(worn));
    JAGE_CHECK(std::abs(skin - 0.5f) < 0.005f && std::abs(cloth - 0.5f) < 0.005f && worn == skin);
    JAGE_CHECK(an::shape_weight(world, body, "SleeveFold") == 0);
}

// A syllable opens the mouth over about a tenth of a second, centred on the moment it sounds.
JAGE_TEST(system, a_baked_mouth_opens_over_a_tenth_of_a_second_in_time_with_the_voice) {
    jage::assets::AudioClip voice{48000, 1, std::vector<float>(48000)};
    for (std::size_t i = 12000; i < 24000; ++i) voice.samples[i] = 0.6f * std::exp(-0.004f * static_cast<float>(i % 436)) * (i % 80 < 40 ? 1.0f : -1.0f);
    an::ClipSource track;
    std::string error;
    JAGE_CHECK(an::bake_lipsync(voice, {}, track, error));
    float fastest = 0, peak = 0, opens = -1;
    for (const auto& shape : track.properties) for (std::size_t i = 1; i < shape.curve.keys.size(); ++i) fastest = std::max(fastest, std::abs(shape.curve.keys[i].value - shape.curve.keys[i - 1].value));
    const auto sum = [&](std::size_t i) { float all = 0; for (const auto& shape : track.properties) all += shape.curve.keys[i].value; return all; };
    for (std::size_t i = 0; i < 60; ++i) peak = std::max(peak, sum(i));
    for (std::size_t i = 0; i < 60 && opens < 0; ++i) if (sum(i) > 0.5f * peak) opens = static_cast<float>(i) / 60;
    std::printf("    a shape changes by at most %.3f a frame, the mouth is half open %.0f ms after the sound begins\n", static_cast<double>(fastest), static_cast<double>((opens - 0.25f) * 1000));
    JAGE_CHECK(fastest < 0.22f && peak > 0.5f && std::abs(opens - 0.25f) < 0.02f);
}

JAGE_TEST(system, baked_visemes_follow_voice_seeks_pauses_and_stop_within_one_frame) {
    an::reset_system();
    an::link_animation_components();
    jage::assets::AudioClip voice{48000, 1, std::vector<float>(48000)};
    for (std::size_t i = 12000; i < 24000; ++i) voice.samples[i] = i % 200 < 100 ? 0.6f : -0.6f;
    an::ClipSource track;
    std::string error;
    JAGE_CHECK(an::bake_lipsync(voice, {}, track, error));
    JAGE_CHECK(track.properties.size() == 4);
    an::register_clip(kClip, an::compress(track, an::Compression{}));
    namespace audio = jage::audio;
    auto& engine = audio::engine();
    audio::EngineDesc desc;
    desc.device = "offline";
    JAGE_CHECK(engine.start(desc, error));
    const auto clip = audio::make_clip(voice, audio::ClipFormat::Float32, "line", error);
    audio::PlaybackParams params;
    params.spatial = audio::SpatialMode::TwoD;
    playing_line = engine.play(clip, params);
    JAGE_CHECK(engine.active(playing_line));
    an::set_voice_clock([](ecs::World&, std::uint64_t) {
        auto& mixer = audio::engine();
        return mixer.active(playing_line) ? mixer.voice(playing_line).time : -1.0;
    });
    ecs::World w;
    const auto e = w.create<an::BlendShapes>();
    w.get<an::BlendShapes>(e)->lip_track.id = kClip;
    const auto hash = ecs::world_hash(w);
    auto speaking = [&] {
        an::present_world(w, 0.5f, 0.137f);
        float sum = 0;
        for (auto name : {"OH", "AA", "EE", "SS"}) sum += an::shape_weight(w, e, name, 0);
        return sum > 0.5f;  // half open
    };
    double onset = -1, release = -1;
    for (int frame = 0; frame < 40; ++frame) {
        engine.frame(1.0 / 60);
        const double seconds = engine.voice(playing_line).time;
        if (speaking()) {
            if (onset < 0) onset = seconds;
        } else if (onset >= 0 && release < 0) release = seconds;
    }
    std::printf("viseme onset %.6f s, release %.6f s on voice clock\n", onset, release);
    JAGE_CHECK(std::abs(onset - 0.25) <= 1.0 / 60 && std::abs(release - 0.50) <= 1.0 / 60);
    engine.seek(playing_line, 0.33);
    engine.frame(1.0 / 60);
    JAGE_CHECK(std::abs(engine.voice(playing_line).time - 0.33 - 1.0 / 60) < 0.001);
    JAGE_CHECK(speaking() && speaking());
    engine.stop(playing_line);
    engine.frame(0.1);
    JAGE_CHECK(!speaking());
    engine.stop();
    JAGE_CHECK(hash == ecs::world_hash(w));
    an::set_voice_clock(nullptr);
}

JAGE_TEST(system, a_lip_track_that_does_not_load_is_named_once) {
    an::reset_system();
    an::link_animation_components();
    static int named = 0;
    named = 0;
    void* before_user = nullptr;
    const auto before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void*) { named += d.message.find("lip track 00000000000000b2") != std::string_view::npos; }, nullptr);
    an::set_voice_clock([](ecs::World&, std::uint64_t) { return 0.1; });
    ecs::World w;
    const auto e = w.create<an::BlendShapes>();
    w.get<an::BlendShapes>(e)->lip_track.id = 0xb2;
    for (int i = 0; i < 3; ++i) an::present_world(w, 0.5f, 0.01f);
    an::set_voice_clock(nullptr);
    jage::core::set_diagnostic_sink(before, before_user);
    JAGE_CHECK(named == 1);
}

JAGE_TEST(system, two_meshes_share_one_animated_shape_weight) {
    an::reset_system();
    an::link_animation_components();
    jage::assets::Model model;
    std::string error;
    if (!an::load_model_file(JAGE_ASSETS_MODEL_FIXTURES "/face.gltf", model, error) || model.clips.empty()) { JAGE_CHECK(false); return; }
    model.meshes.push_back(model.meshes.front());
    model.nodes.push_back(model.nodes.front());
    model.nodes.back().name = "Teeth";
    model.nodes.back().mesh = 1;
    auto& channels = model.clips.front().channels;
    channels.push_back(channels.front());
    channels.back().node = 1;
    an::ClipSource source;
    JAGE_CHECK(an::clip_from_model(model, 0, source, error));
    JAGE_CHECK(source.properties.size() == 2);
    if (source.properties.empty()) return;
    auto check = [](const an::ClipSource& src) {
        an::reset_system();
        an::register_clip(kClip, an::compress(src, an::Compression{}));
        an::register_graph(kGraph, walk_graph(kClip, 0));
        ecs::World world;
        const auto e = world.create<an::Animator>();
        world.get<an::Animator>(e)->graph.id = kGraph;
        an::tick_world(world, 0.5);
        const float weight = an::shape_weight(world, e, "Smile");
        std::printf("    shared Smile at half time: %.6f\n", static_cast<double>(weight));
        JAGE_CHECK(std::abs(weight - 0.5f) < 0.002f);
    };
    check(source);
    channels.back().values.back() = 0.25f;
    JAGE_CHECK(an::clip_from_model(model, 0, source, error));
    JAGE_CHECK(source.properties.size() == 2);
    source.properties.push_back(source.properties.front());
    check(source);
}

JAGE_TEST(system, one_shape_batch_resolves_child_overrides_parent_curves_and_mesh_defaults) {
    an::reset_system();
    an::link_animation_components();
    ecs::World world;
    const auto parent = world.create<an::BlendShapes>();
    const auto child = world.create<an::BlendShapes>();
    JAGE_CHECK(ecs::set_parent(world, child, parent));
    const jage::schema::StringId names[] = {jage::schema::intern("Smile"), jage::schema::intern("Blink"), jage::schema::intern("Jaw")};
    an::set_shape_weight(*world.get<an::BlendShapes>(parent), "Smile", 1);
    world.get<an::BlendShapes>(parent)->animated.push_back({names[1], 0.75f});
    an::set_shape_weight(*world.get<an::BlendShapes>(child), "Smile", 0);
    float weights[] = {0.5f, 0, 0.25f};
    an::shape_weights(world, child, names, weights);
    JAGE_CHECK(weights[0] == 0 && weights[1] == 0.75f && weights[2] == 0.25f);
}
