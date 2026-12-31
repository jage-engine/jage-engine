// Test-scene probes of the animation subsystem: a clip survives compression, a state machine transitions, a pose is the same
// on any number of threads, the locomotion warps move the legs as their geometry says, a warp window lands its root.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage/animation/animator.hpp"
#include "jage/animation/clip_solve.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/tools.hpp"
#include "jage/animation/modifiers.hpp"
#include "jage/animation/full_body_ik.hpp"
#include "jage/animation/ik.hpp"
#include "jage/animation/interaction.hpp"
#include "jage/animation/hands.hpp"
#include "jage/animation/motion_matching.hpp"
#include "jage/animation/traversal.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/animation/system.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"

namespace jage::animation {
namespace {

Skeleton probe_rig() {
    Skeleton s;
    s.names = {"root", "hips", "spine", "head", "leg"};
    s.parents = {-1, 0, 1, 2, 1};
    s.rest = {Bone{}, Bone{{0, 1, 0}, {}, {1, 1, 1}}, Bone{{0, 0.3f, 0}, {}, {1, 1, 1}}, Bone{{0, 0.4f, 0}, {}, {1, 1, 1}}, Bone{{0.1f, -0.1f, 0}, {}, {1, 1, 1}}};
    return s;
}

Clip probe_clip(const Skeleton& rig, float speed) {
    ClipSource src;
    src.name = "swing";
    src.duration = 1;
    src.sample_rate = 30;
    src.settings.loop = true;
    BoneCurves spine;
    spine.bone = "spine";
    spine.has_r = true;
    for (int k = 0; k <= 30; ++k) {
        const float t = static_cast<float>(k) / 30.0f;
        const Quat q = qaxis_angle({0, 0, 1}, 0.6f * static_cast<float>(jage::core::detmath::sin(static_cast<double>(6.2831853f * t * speed))));
        const float v[4] = {q.x, q.y, q.z, q.w};
        for (int c = 0; c < 4; ++c) spine.r[c].keys.push_back(CurveKey{t, v[c], 0, 0, false});
    }
    for (int c = 0; c < 4; ++c) for (std::size_t k = 0; k + 1 < spine.r[c].keys.size(); ++k) { const float sl = (spine.r[c].keys[k + 1].value - spine.r[c].keys[k].value) * 30.0f; spine.r[c].keys[k].out_slope = sl; spine.r[c].keys[k + 1].in_slope = sl; }
    BoneCurves hips;
    hips.bone = "hips";
    hips.has_t = true;
    for (int k = 0; k <= 30; ++k) { const float t = static_cast<float>(k) / 30.0f; hips.t[0].keys.push_back(CurveKey{t, 0, 0, 0, false}); hips.t[1].keys.push_back(CurveKey{t, 1, 0, 0, false}); hips.t[2].keys.push_back(CurveKey{t, t * 1.4f, 1.4f, 1.4f, false}); }
    src.bones = {spine, hips};
    src.events.push_back(ClipEvent{0.5f, "step", 1, 2, "left"});
    return compress(src, Compression{}, &rig);
}

bool probe_clip_roundtrip() {
    const Skeleton rig = probe_rig();
    const Clip c = probe_clip(rig, 1);
    Clip back;
    if (!deserialize_clip(serialize_clip(c), back) || back.kept_keys() != c.kept_keys() || back.events.size() != 1) return false;
    const ClipBinding b = bind_clip(back, rig);
    Pose p = rig.rest;
    sample(back, b, 0.25f, p);
    const Quat want = qaxis_angle({0, 0, 1}, 0.6f);
    return std::abs(std::abs(qdot(p[2].r, want)) - 1.0f) < 1e-4f && c.kept_keys() < c.source_keys;
}

Graph probe_graph() {
    Graph g;
    g.name = "probe";
    g.parameters.push_back(Parameter{"Speed", ParameterType::Float, 0});
    g.parameters.push_back(Parameter{"Jump", ParameterType::Trigger, 0});
    g.motions.push_back(Motion{"Idle", "1", BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
    g.motions.push_back(Motion{"Walk", "2", BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
    Layer l;
    l.name = "Base Layer";
    Machine m;
    m.name = l.name;
    m.path = l.name;
    State idle, walk;
    idle.name = "Idle"; idle.path = "Base Layer.Idle"; idle.motion = 0;
    walk.name = "Walk"; walk.path = "Base Layer.Walk"; walk.motion = 1;
    Transition go;
    go.destination = "Base Layer.Walk";
    go.conditions.push_back(Condition{ConditionMode::Greater, "Speed", 0.5f, -1});
    go.duration = 0.2f;
    idle.transitions.push_back(go);
    Transition back;
    back.destination = "Base Layer.Idle";
    back.conditions.push_back(Condition{ConditionMode::If, "Jump", 0, -1});
    back.duration = 0;
    walk.transitions.push_back(back);
    l.states = {idle, walk};
    m.states = {0, 1};
    m.default_state = 0;
    l.machines.push_back(m);
    g.layers.push_back(l);
    Graph resolved;
    std::vector<std::string> issues;
    (void)graph_from_json(graph_to_json(g), resolved, issues);
    return resolved;
}

bool probe_animation_lod() {
    Avatar avatar;
    avatar.skeleton = probe_rig();
    Graph graph = probe_graph();
    graph.motions[0].clip = "ac01";
    graph.motions[1].clip = "ac02";
    register_clip(0xac01, probe_clip(avatar.skeleton, 1));
    register_clip(0xac02, probe_clip(avatar.skeleton, 2));
    register_avatar(0xac03, avatar);
    register_graph(0xac04, graph);

    ecs::World world;
    const auto settings = world.create<AnimationBudget>();
    world.get<AnimationBudget>(settings)->frame_us = 1000;
    for (int i = 0; i < 500; ++i) {
        const auto e = world.create<Animator, AnimationLod, scene::Transform>();
        auto* a = world.get<Animator>(e);
        a->graph.id = 0xac04;
        a->avatar.id = 0xac03;
        world.get<AnimationLod>(e)->cost_us = 5;
        world.get<AnimationLod>(e)->close.period = 3;
        if (i == 0) world.get<AnimationBudget>(settings)->local_player.id = e.id();
    }
    bool ok = true;
    std::uint32_t peak = 0, interpolated = 0;
    for (int frame = 0; frame < 12; ++frame) {
        tick_world(world, 1.0 / 60);
        present_world(world, 1, 1.0f / 60);
        const Stats s = stats();
        if (frame == 0) {
            ok &= s.evaluated == 500 && s.reserved_us == 2500;
            continue;
        }
        peak = std::max(peak, s.evaluated);
        interpolated += s.interpolated;
        ok &= s.ticked == 500 && s.protected_poses == 1 && s.reserved_us <= 1000;
    }
    forget_world(world);
    core::set_probe_metric("peak_evaluations", peak);
    core::set_probe_metric("interpolated", interpolated);
    return ok && peak >= 166 && peak <= 200 && interpolated > 0;
}

bool probe_state_machine() {
    const Skeleton rig = probe_rig();
    const Clip a = probe_clip(rig, 1), b = probe_clip(rig, 2);
    const Graph g = probe_graph();
    const Clip* clips[] = {&a, &b};
    const auto d = build_definition(g, 7, rig, clips, {});
    AnimatorState s;
    reset(*d, s);
    TickResult r;
    tick(*d, s, 0.1, false, r);
    if (s.layers[0].state != 0 || s.layers[0].next >= 0) return false;
    (void)set_parameter(*d, s, 0, 1.0f);
    tick(*d, s, 0.1, false, r);
    if (s.layers[0].next != 1) return false;
    for (int k = 0; k < 3; ++k) tick(*d, s, 0.1, false, r);
    if (s.layers[0].state != 1 || s.layers[0].next >= 0) return false;
    (void)set_trigger(*d, s, 1, true);
    tick(*d, s, 0.1, false, r);
    return s.layers[0].state == 0 && s.parameters[1] == 0;
}

bool probe_distance_matching() {
    const auto rig = probe_rig();
    auto clip = probe_clip(rig, 1);
    clip.settings.loop = false;
    clip.motion = {{{0, 0, 0}, {}}, {{0, 0, 2}, {}}};
    auto graph = probe_graph();
    graph.layers[0].states[0].distance = "stop";
    const Clip* clips[] = {&clip, &clip};
    const auto def = build_definition(graph, 7, rig, clips, {});
    AnimatorState state;
    DistanceMatch match;
    TickResult result;
    tick(*def, state, 0.1, true, result, nullptr, false, {&match, {}, {0, 0, 4}, 0.1f});
    if (match.state != 0 || match.point.z != 1 || match.sample_time != 0.5f || !result.events.empty()) return false;
    tick(*def, state, 0.1, true, result, nullptr, false, {&match, {0, 0, 1}, {}, 0.1f});
    return match.sample_time == 1 && result.root.position.z == 1;
}

bool probe_threads() {
    const Skeleton rig = probe_rig();
    const Clip a = probe_clip(rig, 1), b = probe_clip(rig, 2);
    const Graph g = probe_graph();
    const Clip* clips[] = {&a, &b};
    const auto d = build_definition(g, 7, rig, clips, {});
    std::vector<AnimatorState> states(64);
    for (std::size_t i = 0; i < states.size(); ++i) { reset(*d, states[i]); (void)set_parameter(*d, states[i], 0, static_cast<float>(i % 2)); }
    TickResult r;
    for (int f = 0; f < 20; ++f) for (AnimatorState& s : states) tick(*d, s, 1.0 / 30.0, false, r);
    std::vector<Pose> serial(states.size()), threaded(states.size());
    for (std::size_t i = 0; i < states.size(); ++i) evaluate(*d, states[i], 0.37f, false, serial[i]);
    jobs::ParallelForDesc pd;
    pd.count = states.size();
    pd.batch = 3;
    pd.fn = [&](std::size_t lo, std::size_t hi) { for (std::size_t i = lo; i < hi; ++i) evaluate(*d, states[i], 0.37f, false, threaded[i]); };
    jobs::Counter done;
    pd.signal = &done;
    jobs::parallel_for(pd);
    jobs::wait(done);
    for (std::size_t i = 0; i < states.size(); ++i) if (serial[i].size() != threaded[i].size() || std::memcmp(serial[i].data(), threaded[i].data(), serial[i].size() * sizeof(Bone)) != 0) return false;
    return true;
}

// the knuckles and finger lengths of the engine's mannequin fixture, bones along x or along y with metacarpals and a rest curl
Skeleton probe_hand(bool along_x, bool drop) {
    Skeleton s;
    s.names = {"root", "hand_l"};
    s.parents = {-1, 0};
    s.rest = {Bone{}, Bone{}};
    const Vec3 roots[5] = {{.095f, .022f, 0}, {.095f, .006f, 0}, {.095f, -.01f, 0}, {.095f, -.025f, 0}, {.02f, .03f, -.01f}};
    const float lengths[5][2] = {{.045f, .03f}, {.0486f, .0324f}, {.045f, .03f}, {.036f, .024f}, {.05f, .036f}};
    for (std::size_t d = 0; d < 5; ++d) {
        if (drop && d == 2) continue;
        const Quat aim = d == 4 ? qaxis_angle({0, 0, 1}, .6435f) : Quat{};
        const Quat axes = along_x ? Quat{} : qaxis_angle({0, 0, 1}, -1.5707963f);
        int parent = 1;
        Quat parent_model{};
        Vec3 parent_pos{};
        if (!along_x && d < 4) {
            s.names.push_back(std::string(kHandDigits[d]) + "_metacarpal_l");
            s.parents.push_back(1);
            s.rest.push_back(Bone{mul(roots[d], .2f), axes, {1, 1, 1}});
            parent = static_cast<int>(s.size()) - 1;
            parent_model = axes;
            parent_pos = mul(roots[d], .2f);
        }
        Vec3 pos = roots[d];
        for (int k = 0; k < (drop && d == 3 ? 2 : 3); ++k) {
            const Quat curl = along_x ? Quat{} : qaxis_angle({0, 1, 0}, .17f * static_cast<float>(k + 1));
            const Quat model = qmul(qmul(curl, aim), axes);
            s.names.push_back(std::string(kHandDigits[d]) + "_0" + std::to_string(k + 1) + "_l");
            s.parents.push_back(parent);
            s.rest.push_back(Bone{qrotate(qconj(parent_model), sub(pos, parent_pos)), qmul(qconj(parent_model), model), {1, 1, 1}});
            parent = static_cast<int>(s.size()) - 1;
            parent_model = model;
            parent_pos = pos;
            if (k < 2) pos = add(pos, qrotate(qmul(curl, aim), Vec3{lengths[d][k], 0, 0}));
        }
    }
    return s;
}

// curled fingers point alike on other bone axes, also without a ring finger and with a two-bone little finger
bool probe_hand_retarget() {
    const Skeleton src = probe_hand(true, false);
    for (const bool drop : {false, true}) {
        const Skeleton dst = probe_hand(false, drop);
        HandRig a, b;
        HandRetarget r;
        std::string error;
        if (!hand_rig(src, nullptr, Side::Left, a, error) || !hand_rig(dst, nullptr, Side::Left, b, error) || b.missing.size() != (drop ? 4u : 0u)) return false;
        if (!make_hand_retarget(a, b, r, error) || qangle(r.align) > 1e-4f) return false;
        Pose sp = src.rest, dp = dst.rest, sm, dm;
        sp[static_cast<std::size_t>(a.bones[0])].r = qaxis_angle({0, 1, 0}, .9f);
        sp[static_cast<std::size_t>(a.bones[1])].r = qaxis_angle({0, 1, 0}, .6f);
        sp[static_cast<std::size_t>(a.bones[10])].r = qaxis_angle({0, 1, 0}, .7f);
        sp[static_cast<std::size_t>(a.bones[13])].r = qaxis_angle({0, 1, 0}, .5f);
        retarget_hand(r, src, dst, sp, dp, false);
        src.to_model(sp, sm);
        dst.to_model(dp, dm);
        for (const std::size_t i : {std::size_t{0}, std::size_t{1}, std::size_t{9}, std::size_t{12}, std::size_t{13}}) {
            const auto at = [](const Pose& m, int bone) { return m[static_cast<std::size_t>(bone)].t; };
            const Vec3 ds = normalize(sub(at(sm, a.bones[i + 1]), at(sm, a.bones[i]))), dd = normalize(sub(at(dm, b.bones[i + 1]), at(dm, b.bones[i])));
            if (dot(qrotate(r.align, ds), dd) < .99996f) return false;
        }
    }
    return true;
}

// a body whose hips sway and dip over feet that should stand: the solve keeps heel and ball in place and out of the floor
bool probe_clip_contacts() {
    Skeleton rig;
    const auto bone = [&rig](const char* name, int parent, Vec3 at) { rig.names.push_back(name); rig.parents.push_back(parent); rig.rest.push_back(Bone{at, {}, {1, 1, 1}}); return static_cast<int>(rig.size()) - 1; };
    const int hips = bone("Hips", bone("root", -1, {}), {0, .95f, 0});
    const int chest = bone("Chest", bone("Spine", hips, {0, .12f, 0}), {0, .2f, 0});
    bone("Head", bone("Neck", chest, {0, .22f, 0}), {0, .1f, 0});
    for (const float side : {1.0f, -1.0f}) {
        const std::string name = side > 0 ? "Left" : "Right";
        bone((name + "Hand").c_str(), bone((name + "LowerArm").c_str(), bone((name + "UpperArm").c_str(), chest, {.17f * side, .15f, 0}), {.27f * side, 0, 0}), {.25f * side, 0, 0});
        bone((name + "Toes").c_str(), bone((name + "Foot").c_str(), bone((name + "LowerLeg").c_str(), bone((name + "UpperLeg").c_str(), hips, {.1f * side, -.05f, 0}), {0, -.42f, .02f}), {0, -.41f, -.02f}), {0, -.06f, .14f});
    }
    const Avatar avatar = auto_map(rig, *builtin_profile("humanoid"));
    if (!avatar.issues.empty()) return false;
    ClipSource src;
    src.name = "sway";
    src.duration = 1;
    src.sample_rate = 30;
    src.settings.loop = true;
    BoneCurves way;
    way.bone = "Hips";
    way.has_t = true;
    for (int k = 0; k <= 30; ++k) {
        const float t = static_cast<float>(k) / 30.0f, turn = 6.2831853f * t;
        const float at[3] = {.04f * static_cast<float>(core::detmath::sin(static_cast<double>(turn))), .93f + .015f * static_cast<float>(core::detmath::cos(static_cast<double>(turn))), 0};
        for (int c = 0; c < 3; ++c) way.t[c].keys.push_back(CurveKey{t, at[c], 0, 0, false});
    }
    for (Curve& c : way.t) for (std::size_t k = 0; k + 1 < c.keys.size(); ++k) c.keys[k].out_slope = c.keys[k + 1].in_slope = (c.keys[k + 1].value - c.keys[k].value) * 30.0f;
    src.bones = {way};
    std::vector<Contact> stands;
    for (const char* limb : {"L", "R"}) for (const ContactPart part : {ContactPart::Heel, ContactPart::Ball}) stands.push_back(Contact{limb, part, 0, 1, {}});
    set_contacts(src.markers, stands, src.duration, true);
    SolveReport report;
    const Clip still = compress(solve_clip(compress(src, Compression{}, &rig), avatar, {}, report), Compression{}, &rig);
    const ClipCheck was = report.before, is = check_clip({&still, &avatar}, stands);
    return report.remarks.empty() && was.slip > .05f && is.slip < .001f && is.below < .001f && is.above < .001f;
}

// a tail of four bones: both reaching solvers meet a target, the aim points the tip, a hinge stays a hinge
bool probe_ik_chains() {
    Skeleton sk;
    sk.names = {"tail_a", "tail_b", "tail_c", "tail_d"};
    sk.parents = {-1, 0, 1, 2};
    sk.rest = {Bone{{0, 1, 0}}, Bone{{0, 0, -.2f}}, Bone{{0, 0, -.2f}}, Bone{{0, 0, -.2f}}};
    const int chain[] = {0, 1, 2, 3};
    const JointLimit hinge[] = {{1, {1, 0, 0}, 0, -2, 2}};
    const auto rest = [&] { PoseSpace p{&sk, sk.rest, {}}; p.build(); return p; };
    ChainGoal goal{{.2f, 1.2f, -.35f}};
    for (int solver = 0; solver < 2; ++solver) for (const bool limited : {false, true}) {
        PoseSpace p = rest();
        const std::span<const JointLimit> limits = limited ? std::span<const JointLimit>(hinge) : std::span<const JointLimit>{};
        (void)(solver == 0 ? fabrik_ik(p, chain, goal, limits) : ccd_ik(p, chain, goal, limits));
        if (length(sub(p.model[3].t, goal.position)) > .001f) return false;
        if (limited && std::abs(p.local[1].r.y) + std::abs(p.local[1].r.z) > 1e-4f) return false;
    }
    PoseSpace p = rest();
    goal.position = {2, 2, -1};
    (void)aim_ik(p, chain, {0, 0, -1}, {0, 1, 0}, goal);
    return qangle(qfrom_to(qrotate(p.model[3].r, {0, 0, -1}), sub(goal.position, p.model[3].t))) < .01f;
}

bool probe_interaction() {
    ecs::World w;
    const auto actor = w.create<Animator>(), lever = w.create<InteractionTarget>();
    auto& at = *w.get<InteractionTarget>(lever);
    at.reach = at.release = .1f;
    at.hold = .1f;
    if (start_interaction(w, actor, actor) || !start_interaction(w, actor, lever) || start_interaction(w, actor, lever)) return false;
    float most = 0;
    int ticks = 0;
    for (; ticks < 60 && !w.get_read<Interactions>(actor)->active.empty(); ++ticks) {
        step_interactions(w, actor, 1.0 / 60);
        for (const Interaction& x : w.get_read<Interactions>(actor)->active) most = std::max(most, x.weight);
    }
    return most == 1 && ticks > 15 && ticks < 25;
}

bool probe_full_body_ik() {
    Skeleton sk;
    sk.names = {"Hips", "Spine", "LeftShoulder", "LeftUpperArm", "LeftLowerArm", "LeftHand"};
    sk.parents = {-1, 0, 1, 2, 3, 4};
    sk.rest = {Bone{{0,1,0}}, Bone{{0,.2f,0}}, Bone{{.06f,.2f,0}}, Bone{{.14f,0,0}}, Bone{{.3f,0,0}}, Bone{{.3f,0,0}}};
    const FullBodyRig rig(sk);
    PoseSpace pose{&sk, sk.rest, {}};
    pose.build();
    IkTargets goals{};
    auto& hand = goals[FullBodyRig::LeftHand];
    hand.position_weight = 1;
    hand.model.t = {.3f,1.3f,.45f};
    full_body_ik(pose, rig, {}, goals);
    if (length(sub(pose.model.back().t, hand.model.t)) > .001f) return false;
    auto& elbow = goals[static_cast<std::size_t>(IkSlot::LeftElbow)];
    for (const float side : {1.0f, -1.0f}) {
        elbow = {Bone{{.25f, 1.35f + side, .2f}}, 1};
        full_body_ik(pose, rig, {}, goals);
        if ((pose.model[4].t.y - 1.35f) * side < .05f || length(sub(pose.model.back().t, hand.model.t)) > .001f) return false;
    }
    elbow = {};
    hand.model.t.z = 2;
    full_body_ik(pose, rig, {}, goals);
    return pose.model.front().t.z > .1f && qangle(pose.local[1].r) > .01f;
}

// a biped's legs under the three locomotion warps: the stride scales and the hips sink, a quarter turn puts the feet on the
// new line while the head keeps the facing, a locked foot stays in the world under a capsule that moves on
bool probe_shapes() {
    const auto angle = corrective_weight({}, qaxis_angle({1, 0, 0}, 0.78539816f), {});
    assets::AudioClip voice{48000, 1, std::vector<float>(9600, 0.3f)};  // a vowel held for 12 frames, where a shape opens over nine
    std::string error;
    ClipSource track;
    if (std::abs(angle - 0.5f) > 0.001f || !bake_lipsync(voice, {}, track, error)) return false;
    const auto clip = compress(track);
    if (clip.properties.size() != 4) return false;
    const float begins = sample_property(clip, 0, 0), held = sample_property(clip, 0, 0.1f), ends = sample_property(clip, 0, 0.2f);
    return begins > 0.5f && begins < 0.7f && held > 0.99f && ends < 0.01f && sample_property(clip, 1, 0.1f) < 0.01f;
}

bool probe_locomotion_warp() {
    Skeleton s;
    s.names = {"root", "hips", "spine", "head", "thigh.L", "shin.L", "foot.L", "thigh.R", "shin.R", "foot.R"};
    s.parents = {-1, 0, 1, 2, 1, 4, 5, 1, 7, 8};
    auto at = [](float x, float y, float z) { return Bone{{x, y, z}, {}, {1, 1, 1}}; };
    s.rest = {at(0, 0, 0), at(0, 0.86f, 0), at(0, 0.3f, 0), at(0, 0.4f, 0), at(0.1f, 0, 0), at(0, -0.42f, 0), at(0, -0.42f, 0), at(-0.1f, 0, 0), at(0, -0.42f, 0), at(0, -0.42f, 0)};
    PoseSpace p{&s, s.rest, {}};
    p.build();
    const Quat flat{};
    two_bone_ik(p, 6, {0.1f, 0.08f, 0.2f}, &flat, {0, 0, 1}, 1);
    two_bone_ik(p, 9, {-0.1f, 0.08f, -0.2f}, &flat, {0, 0, 1}, 1);
    auto close_to = [](Vec3 a, Vec3 b) { return length(sub(a, b)) < 2e-3f; };
    const int feet[] = {6, 9}, spine[] = {2};
    const float hips_before = p.model[1].t.y;
    const float drop = stride_warp(p, 1, feet, {0, 0, 1}, 1.5f, 0.15f);
    if (!close_to(p.model[6].t, {0.1f, 0.08f, 0.3f}) || !close_to(p.model[9].t, {-0.1f, 0.08f, -0.3f}) || drop <= 0.01f || std::abs(hips_before - drop - p.model[1].t.y) > 1e-5f) return false;
    orientation_warp(p, 1, spine, 1.5707964f, 1);
    if (!close_to(p.model[6].t, {0.3f, 0.08f, -0.1f}) || !close_to(qrotate(p.model[3].r, {0, 0, 1}), {0, 0, 1}) || !close_to(qrotate(p.model[1].r, {0, 0, 1}), {1, 0, 0})) return false;
    FootLockState lock;
    const FootLockSettings settings{};
    Bone capsule;
    foot_lock(p, lock, 6, true, capsule, settings, 1.0f / 60.0f);
    const Vec3 planted = p.model[6].t;
    capsule.t = {0, 0, 0.1f};
    foot_lock(p, lock, 6, true, capsule, settings, 1.0f / 60.0f);
    if (!lock.planted || !close_to(p.model[6].t, sub(planted, capsule.t))) return false;
    for (int k = 0; k < 10; ++k) foot_lock(p, lock, 6, false, capsule, settings, 1.0f / 60.0f);
    return !lock.planted && lock.weight == 0;
}

// a climb whose root rises 0.6 m inside a warp window lands on a ledge 1.7 m up at 30 steps a second, and a 5 m one is refused
bool probe_motion_warp() {
    ClipSource src;
    src.name = "climb";
    src.duration = 1;
    src.sample_rate = 30;
    src.root_bone = "root";
    BoneCurves root;
    root.bone = "root";
    root.has_t = true;
    for (int k = 0; k <= 30; ++k) {
        const float t = static_cast<float>(k) / 30.0f;
        root.t[0].keys.push_back(CurveKey{t, 0, 0, 0, false});
        root.t[1].keys.push_back(CurveKey{t, t, 1, 1, false});
        root.t[2].keys.push_back(CurveKey{t, 0.5f * t, 0.5f, 0.5f, false});
    }
    src.bones.push_back(root);
    WarpWindow w;
    w.target = "ledge";
    w.start = 0.2f;
    w.end = 0.8f;
    w.max_scale[1] = 3;
    src.warp.push_back(w);
    const Skeleton rig = probe_rig();
    const Clip clip = compress(src, Compression{}, &rig);
    auto climb = [&](float height, WarpTarget& out) {
        MotionWarp mw;
        WarpTarget t;
        t.name.hash = core::fnv1a64("ledge");
        t.position = {0, static_cast<double>(height), 0.4};
        mw.targets.push_back(t);
        WarpInput in;
        in.warp = &mw;
        for (int k = 0; k < 30; ++k) {
            const RootDelta d = warped_root_motion(clip, 0, static_cast<float>(k) / 30.0f, static_cast<float>(k + 1) / 30.0f, in);
            in.position = add(in.position, qrotate(in.rotation, d.position));
            in.rotation = qnormalize(qmul(in.rotation, d.rotation));
        }
        out = mw.targets[0];
        return in.position;
    };
    WarpTarget landed, refused;
    const Vec3 at = climb(1.7f, landed);
    const Vec3 after = add(Vec3{0, 1.7f, 0.4f}, root_motion(clip, 0.8f, 1).position);
    (void)climb(5, refused);
    return landed.result == WarpResult::Landed && length(sub(at, after)) < 0.01f && refused.result == WarpResult::RefusedScale && refused.axis == 1 && std::abs(refused.asked - 4.8f / 0.6f) < 0.05f;
}

bool probe_motion_matching() {
    Skeleton sk;
    sk.names = {"root", "Hips", "LeftUpperLeg", "LeftLowerLeg", "LeftFoot", "RightUpperLeg", "RightLowerLeg", "RightFoot"};
    sk.parents = {-1, 0, 1, 2, 3, 1, 5, 6};
    sk.rest = {Bone{}, Bone{{0, 0.9f, 0}, {}, {1, 1, 1}},
               Bone{{-0.1f, 0, 0}, {}, {1, 1, 1}}, Bone{{0, -0.45f, 0}, {}, {1, 1, 1}}, Bone{{0, -0.45f, 0}, {}, {1, 1, 1}},
               Bone{{0.1f, 0, 0}, {}, {1, 1, 1}}, Bone{{0, -0.45f, 0}, {}, {1, 1, 1}}, Bone{{0, -0.45f, 0}, {}, {1, 1, 1}}};
    auto make_walk = [&](std::string name, float speed_z) {
        ClipSource src;
        src.name = std::move(name);
        src.duration = 1.0f;
        src.sample_rate = 30.0f;
        src.root_bone = "root";
        src.settings.loop = true;
        BoneCurves root;
        root.bone = "root";
        root.has_t = true;
        for (int k = 0; k <= 30; ++k) {
            const float t = static_cast<float>(k) / 30.0f;
            root.t[0].keys.push_back(CurveKey{t, 0, 0, 0, false});
            root.t[1].keys.push_back(CurveKey{t, 0, 0, 0, false});
            root.t[2].keys.push_back(CurveKey{t, t * speed_z, speed_z, speed_z, false});
        }
        src.bones = {root};
        src.markers.push_back(ClipMarker{0.0f, "plant.L"});
        src.markers.push_back(ClipMarker{0.5f, "lift.L"});
        src.markers.push_back(ClipMarker{0.5f, "plant.R"});
        src.markers.push_back(ClipMarker{1.0f, "lift.R"});
        return compress(src, Compression{}, &sk);
    };
    const Clip idle = make_walk("idle", 0.0f), walk = make_walk("walk", 1.5f), run = make_walk("run", 4.5f);
    PoseDbDocument doc;
    doc.name = "probe_mm";
    doc.clips = {{"0000000000000001", 1, true, 0.0f, 0, 0}, {"0000000000000002", 1, true, 0.0f, 0, 0}, {"0000000000000003", 1, true, 0.0f, 0, 0}};
    const Clip* list[] = {&idle, &walk, &run};
    PoseDatabase db, back;
    std::vector<std::string> warnings;
    std::string error;
    if (!build_pose_database(doc, sk, nullptr, list, db, warnings, error)) return false;
    if (!deserialize_pose_database(serialize_pose_database(db), back, error) || back.frames.size() != db.frames.size()) return false;
    core::Rng rng = core::Rng::stream(0x1811u, "animation");
    for (int i = 0; i < 32; ++i) {
        const float vz = static_cast<float>(rng.uniform() * 5.0);
        const TrajectoryPoint traj[3] = {{0.2f, {0, vz * 0.2f}, 0}, {0.4f, {0, vz * 0.4f}, 0}, {0.6f, {0, vz * 0.6f}, 0}};
        std::array<float, kFeatureDim> q{};
        build_pose_query(db, i % static_cast<int>(db.frames.size()), traj, q);
        PoseSearchParams sp;
        sp.current_clip = 1;
        sp.current_frame = static_cast<std::int32_t>(db.clip_infos[1].first_frame + 5);
        const PoseSearchResult a = search_pose_database(db, q, sp);
        const PoseSearchResult b = search_pose_database_brute(db, q, sp);
        if (a.frame_index != b.frame_index) return false;
    }
    return true;
}

// Traversal queries on boxes: a 1.5 m block is a mantle with the edge on its top, 2.8 m is too high, a thin 1 m wall is a vault with a landing.
bool probe_traversal() {
    link_traversal_components();
    physics::link_physics_components();
    ecs::World w;
    const auto box = [&](Vec3 at, Vec3 size) {
        const ecs::Entity e = w.create<scene::Transform, physics::Collider>();
        w.get<scene::Transform>(e)->position = at;
        w.get<physics::Collider>(e)->size = size;
    };
    box({0, -0.25f, 0}, {40, 0.5f, 40});
    box({0, 0.75f, 1.6f}, {3, 1.5f, 2});
    box({6, 1.4f, 1.6f}, {3, 2.8f, 2});
    box({12, 0.5f, 0.75f}, {3, 1, 0.3f});
    physics::sync(w);
    const Traversal settings;
    const auto at = [&](float x) {
        TraversalQuery q;
        q.feet = {x, 0, 0};
        return find_traversal(w, settings, q);
    };
    const TraversalFind mantle = at(0), tall = at(6), vault = at(12);
    physics::release(w);
    return mantle.action == TraversalAction::Mantle && std::abs(mantle.edge.y - 1.5f) < 0.001f && std::abs(mantle.edge.z - 0.6f) < 0.001f && mantle.target_count == 2 &&
           tall.refusal == TraversalRefusal::TooHigh && vault.action == TraversalAction::Vault && vault.landing_found && std::abs(vault.depth - 0.3f) < 0.001f;
}

}  // namespace
}  // namespace jage::animation

JAGE_TEST_SCENE_PROBE("ik-chains", "animation", &jage::animation::probe_ik_chains);
JAGE_TEST_SCENE_PROBE("interaction", "animation", &jage::animation::probe_interaction);
JAGE_TEST_SCENE_PROBE("full-body-ik", "animation", &jage::animation::probe_full_body_ik);
JAGE_TEST_SCENE_PROBE("hand-retarget", "animation", &jage::animation::probe_hand_retarget);
JAGE_TEST_SCENE_PROBE("clip-contacts", "animation", &jage::animation::probe_clip_contacts);
JAGE_TEST_SCENE_PROBE("distance-matching", "animation", &jage::animation::probe_distance_matching);
JAGE_TEST_SCENE_PROBE("animation-lod", "animation", &jage::animation::probe_animation_lod);
JAGE_TEST_SCENE_PROBE("blend-shapes", "animation", &jage::animation::probe_shapes);
JAGE_TEST_SCENE_PROBE("motion-matching", "animation", &jage::animation::probe_motion_matching);
JAGE_TEST_SCENE_PROBE("motion-warp", "animation", &jage::animation::probe_motion_warp);
JAGE_TEST_SCENE_PROBE("clip-roundtrip", "animation", &jage::animation::probe_clip_roundtrip);
JAGE_TEST_SCENE_PROBE("state-machine", "animation", &jage::animation::probe_state_machine);
JAGE_TEST_SCENE_PROBE("pose-threads", "animation", &jage::animation::probe_threads);
JAGE_TEST_SCENE_PROBE("locomotion-warp", "animation", &jage::animation::probe_locomotion_warp);
JAGE_TEST_SCENE_PROBE("traversal", "animation", &jage::animation::probe_traversal);
