#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <tuple>

#include "jage/animation/full_body_ik.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/tools.hpp"
#include "jage/animation/twist.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/rng.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace sc = jage::scene;

namespace {
using an::Quat;
using an::Vec3;
constexpr float kDeg = 57.29578f, dt = 1.0f / 60;
enum class Form { Below, Beside, InLine };

Quat between(Quat a, Quat b) { return an::qmul(an::qconj(a), b); }
float roll_of(Quat q, Vec3 axis) { return std::remainder(2 * std::atan2(an::dot(Vec3{q.x, q.y, q.z}, axis), q.w) * kDeg, 360.0f); }

// A body whose arms carry twist bones at the shoulder and the middle of the upper arm and at each third of the forearm.
an::Avatar body(Form form) {
    an::Avatar a;
    a.profile = "humanoid";
    std::vector<Vec3> places;
    const auto add = [&](const std::string& name, const std::string& parent, Vec3 at, bool slot = true) {
        const int p = a.skeleton.find(parent);
        a.skeleton.names.push_back(name);
        a.skeleton.parents.push_back(p);
        a.skeleton.rest.push_back(an::Bone{p >= 0 ? an::sub(at, places[static_cast<std::size_t>(p)]) : at});
        places.push_back(at);
        if (slot) a.map.push_back({name, name, true});
    };
    const auto twist = [&](const std::string& name, const std::string& parent, Vec3 at, const std::string& slot, float share) {
        add(name, parent, at, false);
        a.twists.push_back({name, slot, share, 1 - share, true});
    };
    add("Hips", "", {0, .95f, 0});
    add("Spine", "Hips", {0, 1.1f, 0});
    add("Chest", "Spine", {0, 1.3f, 0});
    add("Neck", "Chest", {0, 1.5f, 0});
    add("Head", "Neck", {0, 1.6f, 0});
    for (const std::string side : {"Left", "Right"}) {
        const float x = side == "Left" ? 1.0f : -1.0f;
        const std::string shoulder = side + "Shoulder", upper = side + "UpperArm", fore = side + "LowerArm";
        add(shoulder, "Chest", {.04f * x, 1.44f, 0});
        add(upper, shoulder, {.18f * x, 1.44f, 0});
        const std::string above = form == Form::Beside ? shoulder : upper;
        twist(side + "_upper_0", above, {.18f * x, 1.44f, 0}, upper, 0);
        twist(side + "_upper_1", form == Form::Beside ? side + "_upper_0" : upper, {.32f * x, 1.43f, .02f}, upper, .5f);
        add(fore, upper, {.46f * x, 1.42f, .04f});
        const std::string first = form == Form::Beside ? upper : fore;
        twist(side + "_fore_1", first, {.54f * x, 1.42f, .05f}, fore, 1 / 3.0f);
        twist(side + "_fore_2", form == Form::Below ? fore : side + "_fore_1", {.62f * x, 1.42f, .06f}, fore, 2 / 3.0f);
        add(side + "Hand", form == Form::InLine ? side + "_fore_2" : fore, {.70f * x, 1.42f, .07f});
        add(side + "_palm", side + "Hand", {.76f * x, 1.42f, .07f}, false);
        add(side + "UpperLeg", "Hips", {.1f * x, .9f, 0});
        add(side + "LowerLeg", side + "UpperLeg", {.1f * x, .5f, .03f});
        twist(side + "_calf", side + "LowerLeg", {.1f * x, .29f, .015f}, side + "LowerLeg", .5f);
        add(side + "Foot", side + "LowerLeg", {.1f * x, .08f, 0});
    }
    return a;
}

struct Scene {
    ecs::World w;
    an::Avatar avatar;
    ecs::Entity actor;
    // `turned`: degrees the clip has every twist bone turned about the limb
    explicit Scene(const an::Avatar& a, float turned = 0) : avatar(a) {
        an::reset_system();
        an::link_animation_components();
        an::register_avatar(1, avatar);
        an::ClipSource clip;
        clip.name = "Stand", clip.duration = 1, clip.sample_rate = 60, clip.settings.loop = true;
        for (const an::TwistBinding& t : avatar.twists) {
            an::BoneCurves c;
            c.bone = t.bone, c.has_r = true;
            const Quat q = an::qmul(an::qaxis_angle({1, 0, 0}, turned / kDeg), rig().rest[index(t.bone)].r);
            for (std::size_t k = 0; k < 4; ++k) for (const float at : {0.0f, 1.0f}) c.r[k].keys.push_back({at, k == 0 ? q.x : k == 1 ? q.y : k == 2 ? q.z : q.w, 0, 0, false});
            if (turned != 0) clip.bones.push_back(c);
        }
        an::register_clip(1, an::compress(clip, an::Compression{}, &rig()));
        an::Graph g;
        g.motions.push_back(an::Motion{"Stand", "0000000000000001", an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
        an::Layer l;
        l.name = "Base";
        an::State st;
        st.name = "Stand", st.path = "Base.Stand", st.motion = 0;
        l.states.push_back(st);
        an::Machine m;
        m.path = m.name = "Base", m.default_state = 0;
        m.states.push_back(0);
        l.machines.push_back(m);
        g.layers.push_back(l);
        an::register_graph(1, g);
        actor = w.create<an::Animator, sc::Transform, sc::LocalToWorld>();
        w.get<an::Animator>(actor)->graph.id = w.get<an::Animator>(actor)->avatar.id = 1;
        w.get<sc::LocalToWorld>(actor)->value = an::matrix({});
    }
    const an::Skeleton& rig() const { return avatar.skeleton; }
    std::size_t index(std::string_view bone) const { return static_cast<std::size_t>(rig().find(bone)); }
    std::size_t slot(std::string_view name) const { return static_cast<std::size_t>(avatar.bone_of(name)); }
    template <class T> T& add() { (void)w.add(actor, ecs::type_id<T>()); return *w.get<T>(actor); }
    an::Pose frame() {
        an::tick_world(w, static_cast<double>(dt));
        an::present_world(w, 1, dt);
        return an::last_pose(w, actor);
    }
    an::Pose model(const an::Pose& local) const { an::Pose out; rig().to_model(local, out); return out; }
};
jage::schema::StringId named(std::string_view text) { return jage::schema::intern(text); }
bool same(const an::Bone& a, const an::Bone& b) { return std::memcmp(&a, &b, sizeof a) == 0; }
}  // namespace

// The hand turns 170 degrees one way about the forearm and 170 the other: every twist bone stands at its place's share, whatever solver and form of rig.
JAGE_TEST(twist, a_hand_turned_by_a_solver_rolls_the_forearm_evenly_from_elbow_to_wrist) {
    enum class By { Body, Goal, Chain };
    struct Case { const char* name; Form form; By by; };
    for (const Case& k : {Case{"below, full body", Form::Below, By::Body}, Case{"below, goal", Form::Below, By::Goal}, Case{"below, chain", Form::Below, By::Chain},
                          Case{"beside, full body", Form::Beside, By::Body}, Case{"beside, goal", Form::Beside, By::Goal}, Case{"in line, full body", Form::InLine, By::Body}}) {
        Scene s(body(k.form));
        const an::Pose rest = s.model(s.rig().rest);
        const std::size_t fore = s.slot("LeftLowerArm"), hand = s.slot("LeftHand"), upper = s.slot("LeftUpperArm");
        const Vec3 along = an::normalize(an::sub(rest[hand].t, rest[fore].t)), grip{.45f, 1.30f, .30f};
        float worst = 0, aside = 0, missed = 0, turned = 0, jump = 0;
        std::array<float, 2> last{};
        float wrist = 0;
        for (int step = 0; step <= 136; ++step) {
            const float angle = step <= 34 ? 5 * static_cast<float>(step) : step <= 102 ? 5 * static_cast<float>(68 - step) : 5 * static_cast<float>(step - 136);
            const Quat aim = an::qmul(an::qaxis_angle({0, 1, 0}, -.6f), an::qaxis_angle(along, angle / kDeg));
            if (k.by == By::Body) {
                auto& ik = s.add<an::FullBodyIk>();
                ik.effectors.clear();
                auto& e = ik.effectors.emplace_back();
                e.slot = an::IkSlot::LeftHand, e.position = grip, e.rotation = aim, e.rotation_weight = 1;
            } else if (k.by == By::Goal) {
                auto& ik = s.add<an::IkGoals>();
                ik.goals.clear();
                auto& g = ik.goals.emplace_back();
                g.tip = named("LeftHand"), g.position = grip, g.rotation = aim, g.match_rotation = true, g.pole = {0, -1, 0};
            } else {
                auto& ik = s.add<an::IkChains>();
                ik.chains.clear();
                auto& c = ik.chains.emplace_back();
                c.root = named("LeftUpperArm"), c.tip = named("LeftHand"), c.position = grip, c.rotation = aim, c.rotation_weight = 1;
            }
            const an::Pose p = s.model(s.frame());
            missed = std::max({missed, an::length(an::sub(p[hand].t, grip)) * 1000, an::qangle(an::qnormalize(between(p[hand].r, aim))) * kDeg});
            const auto roll = [&](std::string_view bone, std::size_t limb, Vec3 axis) {
                const std::size_t b = s.index(bone);
                return roll_of(an::qmul(between(p[limb].r, p[b].r), an::qconj(between(rest[limb].r, rest[b].r))), axis);
            };
            wrist += std::remainder(roll("LeftHand", fore, along) - wrist, 360.0f);
            turned = std::max(turned, std::abs(wrist));
            const Vec3 bone = an::normalize(an::sub(rest[fore].t, rest[upper].t));
            const float own = roll_of(an::qmul(between(p[s.slot("LeftShoulder")].r, p[upper].r), an::qconj(between(rest[s.slot("LeftShoulder")].r, rest[upper].r))), bone);
            const float elbow = roll("LeftLowerArm", upper, bone), fore_own = roll("LeftLowerArm", upper, along);
            const std::array<float, 2> now{roll("Left_fore_1", fore, along), roll("Left_fore_2", fore, along)};
            for (std::size_t i = 0; i < 2; ++i) {
                const float share = static_cast<float>(i + 1) / 3, want = share * wrist - (1 - share) * fore_own;
                worst = std::max(worst, std::abs(std::remainder(now[i] - want, 360.0f)));
                if (step > 0) jump = std::max(jump, std::abs(std::remainder(now[i] - last[i], 360.0f)));
            }
            last = now;
            worst = std::max(worst, std::abs(std::remainder(roll("Left_upper_0", upper, bone) + own, 360.0f)));
            worst = std::max(worst, std::abs(std::remainder(roll("Left_upper_1", upper, bone) - (elbow - own) / 2, 360.0f)));
            for (const auto& [name, a, b] : {std::tuple{"Left_upper_0", upper, fore}, std::tuple{"Left_upper_1", upper, fore}, std::tuple{"Left_fore_1", fore, hand}, std::tuple{"Left_fore_2", fore, hand}}) {
                const Vec3 line = an::normalize(an::sub(p[b].t, p[a].t)), off = an::sub(p[s.index(name)].t, p[a].t);
                aside = std::max(aside, an::length(an::sub(off, an::mul(line, an::dot(off, line)))) * 1000);
            }
        }
        std::printf("    %-20s hand up to %.0f degrees about the forearm: twist bones %.3f degrees off their share, %.2f a step of 5, %.4f mm off the bone, the hand %.4f mm or degrees off its goal\n", k.name,
                    static_cast<double>(turned), static_cast<double>(worst), static_cast<double>(jump), static_cast<double>(aside), static_cast<double>(missed));
        JAGE_CHECK(turned > 170 && worst < .1f && jump < 6 && aside < .1f && missed < .5f);
    }
}

// Bug: past three quarters of a turn between forearm and hand the twist bones jumped by their share of a whole round.
JAGE_TEST(twist, a_hand_or_an_elbow_goal_that_goes_round_never_makes_a_twist_bone_jump) {
    for (const Form form : {Form::Below, Form::Beside, Form::InLine}) for (const bool elbow : {false, true}) for (const float way : {1.0f, -1.0f}) {
        Scene s(body(form));
        const an::Pose rest = s.model(s.rig().rest);
        const std::size_t shoulder = s.slot("LeftUpperArm"), fore = s.slot("LeftLowerArm"), hand = s.slot("LeftHand");
        const Vec3 along = an::normalize(an::sub(rest[hand].t, rest[fore].t)), grip{.45f, 1.30f, .30f};
        const Vec3 line = an::normalize(an::sub(grip, rest[shoulder].t)), u = an::normalize(an::cross(line, {0, 1, 0})), v = an::cross(line, u);
        std::array<float, 2> last{};
        float jump = 0, most = 0, left = 0;
        constexpr int kFrames = 270;  // two and a quarter rounds, 180 degrees a second
        for (int i = 0; i <= kFrames + 90; ++i) {
            const float a = way * 3 * static_cast<float>(std::min(i, kFrames)) / kDeg;
            auto& ik = s.add<an::FullBodyIk>();
            ik.effectors.resize(elbow ? 2 : 1);
            auto& e = ik.effectors[0];
            e.slot = an::IkSlot::LeftHand, e.position = grip, e.rotation_weight = 1;
            e.rotation = an::qmul(an::qaxis_angle({0, 1, 0}, -.6f), an::qaxis_angle(along, elbow ? 0 : a));
            if (elbow) ik.effectors[1].slot = an::IkSlot::LeftElbow, ik.effectors[1].position = an::add(grip, an::add(an::mul(u, .4f * std::cos(a)), an::mul(v, .4f * std::sin(a))));
            const an::Pose p = s.model(s.frame());
            const auto roll = [&](std::string_view bone, std::size_t limb) {
                const std::size_t b = s.index(bone);
                return roll_of(an::qmul(between(p[limb].r, p[b].r), an::qconj(between(rest[limb].r, rest[b].r))), along);
            };
            const std::array<float, 2> now{roll("Left_fore_1", fore), roll("Left_fore_2", fore)};
            const float wrist = roll("LeftHand", fore), own = roll("LeftLowerArm", shoulder);
            left = 0;
            for (std::size_t k = 0; k < 2; ++k) {
                const float share = static_cast<float>(k + 1) / 3;
                left = std::max(left, std::abs(std::remainder(now[k] - (share * wrist - (1 - share) * own), 360.0f)));
                if (i > 0) jump = std::max(jump, std::abs(std::remainder(now[k] - last[k], 360.0f)));
            }
            last = now;
            most = std::max(most, std::abs(wrist));
        }
        std::printf("    form %d, %s, way %+.0f: a twist bone turns %.2f degrees in a frame at most, the wrist up to %.0f; at rest %.3f degrees off the share\n", static_cast<int>(form), elbow ? "elbow goal" : "hand",
                    static_cast<double>(way), static_cast<double>(jump), static_cast<double>(most), static_cast<double>(left));
        JAGE_CHECK(jump < 10 && most > 170 && left < .1f);
    }
}

// Goals anywhere in reach: the mannequin's sixteen twist bones stand where retargeting would put them for the solved arm.
JAGE_TEST(twist, the_mannequins_twist_bones_take_the_shares_of_its_avatar) {
    jage::assets::Model m;
    std::string error;
    an::Skeleton rig;
    std::vector<int> joints;
    JAGE_CHECK(an::load_model_file(JAGE_ANIMATION_FIXTURES "/ue5-mannequin/ue5-mannequin-apose.gltf", m, error) && an::skeleton_from_model(m, 0, rig, joints, error));
    if (rig.size() == 0) return;
    Scene s(an::auto_map(rig, *an::builtin_profile("humanoid")));
    auto limbs = an::bind_twists(s.avatar, s.rig());
    JAGE_CHECK(limbs.size() == 8);
    const an::Pose rest = s.model(s.rig().rest);
    jage::core::Rng rng = jage::core::Rng::stream(4, "animation");
    const auto any = [&](double from, double to) { return static_cast<float>(from + rng.uniform() * (to - from)); };
    const std::array<const char*, 4> slots{"LeftHand", "RightHand", "LeftFoot", "RightFoot"};
    const std::array<const char*, 4> roots{"LeftUpperArm", "RightUpperArm", "LeftUpperLeg", "RightUpperLeg"};
    float worst = 0, most = 0, missed = 0;
    an::Pose solved;
    for (int round = 0; round < 50; ++round) {
        auto& ik = s.add<an::FullBodyIk>();
        ik.effectors.clear();
        std::array<an::Bone, 4> goals{};
        for (std::size_t i = 0; i < slots.size(); ++i) {
            auto& e = ik.effectors.emplace_back();
            const an::Bone& at = rest[s.slot(slots[i])];
            e.slot = static_cast<an::IkSlot>(i), e.rotation_weight = 1;
            const Vec3 off{any(-.12, .12), any(0, .15), any(-.12, .12)}, about{any(-1, 1), any(-1, 1), any(-1, 1)};
            const float angle = any(-1.2, 1.2);
            const Vec3 root = rest[s.slot(roots[i])].t, limb = an::sub(at.t, root), reach = an::add(limb, off);
            e.position = an::add(root, an::mul(an::normalize(reach), std::min(an::length(reach), an::length(limb))));
            e.rotation = an::qnormalize(an::qmul(an::qaxis_angle(an::normalize(about), angle), at.r));
            goals[i].t = e.position;
            goals[i].r = e.rotation;
        }
        solved = s.frame();
        const an::Pose model = s.model(solved);
        for (std::size_t i = 0; i < slots.size(); ++i) {
            const an::Bone& tip = model[s.slot(slots[i])];
            const float distance = an::length(an::sub(tip.t, goals[i].t)) * 1000, angle = an::qangle(an::qnormalize(between(tip.r, goals[i].r))) * kDeg;
            JAGE_CHECK(distance < .5f && angle < .5f);
            missed = std::max({missed, distance, angle});
        }
        for (const an::TwistLimb& l : limbs) {
            const auto a = static_cast<std::size_t>(l.bone), b = static_cast<std::size_t>(l.next);
            const auto local_roll = [&](std::size_t bone, Vec3 axis) { return roll_of(an::qmul(solved[bone].r, an::qconj(s.rig().rest[bone].r)), axis); };
            const float next = local_roll(b, l.axis), own = local_roll(a, an::qrotate(s.rig().rest[a].r, l.axis));
            for (const auto& share : l.shares) {
                const float got = local_roll(static_cast<std::size_t>(share.bone), l.axis);
                worst = std::max(worst, std::abs(std::remainder(got - (share.child * next - share.undo * own), 360.0f)));
                most = std::max(most, std::abs(got));
            }
        }
    }
    std::printf("    50 poses, both hands and feet at most %.4f mm or degrees off their goals\n", static_cast<double>(missed));
    an::PoseSpace space;
    space.skeleton = &s.rig();
    double seconds = 0;
    constexpr int kRounds = 2000;
    for (int i = 0; i < kRounds; ++i) {
        space.local = solved;
        for (const an::TwistLimb& l : limbs) for (const auto& share : l.shares) space.local[static_cast<std::size_t>(share.bone)] = s.rig().rest[static_cast<std::size_t>(share.bone)];
        space.build();
        const auto from = jage::core::now();
        const std::size_t turned = an::follow_twists(space, s.rig().rest, limbs, dt);
        seconds += static_cast<double>(jage::core::now() - from) * 1e-9;
        if (turned != 8) { JAGE_CHECK(turned == 8); break; }
    }
    std::printf("    sixteen twist bones up to %.1f degrees, %.3f off their shares; %.2f us for four turned arms and legs of %zu bones\n", static_cast<double>(most), static_cast<double>(worst), seconds * 1e6 / kRounds, s.rig().size());
    JAGE_CHECK(worst < .1f && most > 20);
}

// The clip's own twist stays bit for bit on every limb no solver turned, and on all of them where the component is off.
JAGE_TEST(twist, a_limb_no_solver_turned_keeps_the_clips_twist) {
    for (const Form form : {Form::Below, Form::Beside, Form::InLine}) {
        Scene s(body(form), 25);
        const an::Pose clip = s.frame();
        JAGE_CHECK(an::qangle(between(s.rig().rest[s.index("Left_fore_1")].r, clip[s.index("Left_fore_1")].r)) * kDeg > 20);
        auto& ik = s.add<an::FullBodyIk>();
        const auto untouched = [&] {
            const an::Pose p = s.frame();
            int differ = 0;
            for (const an::TwistBinding& t : s.avatar.twists) differ += !same(p[s.index(t.bone)], clip[s.index(t.bone)]);
            return static_cast<int>(s.avatar.twists.size()) - differ;
        };
        JAGE_CHECK(untouched() == 10);
        auto& e = ik.effectors.emplace_back();
        e.slot = an::IkSlot::LeftHand, e.rotation_weight = 1;
        const an::Bone hand = s.model(clip)[s.slot("LeftHand")];
        e.position = hand.t, e.rotation = an::qmul(an::qaxis_angle({1, 0, 0}, 1.2f), hand.r);
        const int others = untouched();
        // the turn comes on top of the clip's
        const float added = roll_of(between(clip[s.index("Left_fore_1")].r, s.frame()[s.index("Left_fore_1")].r), {1, 0, 0});
        std::printf("    form %d: %d of 10 twist bones as the clip has them, the first of the turned forearm %.1f degrees on\n", static_cast<int>(form), others, static_cast<double>(added));
        JAGE_CHECK(others >= 6 && others <= 8 && added > 15 && added < 30);
        s.add<an::TwistBones>().enabled = false;
        JAGE_CHECK(untouched() == 10);
    }
}
