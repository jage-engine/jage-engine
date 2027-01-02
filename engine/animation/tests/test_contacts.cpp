#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <tuple>
#include <vector>

#include "jage/animation/avatar.hpp"
#include "jage/animation/clip_solve.hpp"
#include "jage/animation/contacts.hpp"
#include "jage/animation/modifiers.hpp"
#include "jage/animation/tools.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/detmath.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace an = jage::animation;

namespace {
using an::Quat;
using an::Vec3;
using jage::core::detmath::cosf;
using jage::core::detmath::sinf;

std::string fixture(std::string_view name) { return jage::platform::join(JAGE_ANIMATION_FIXTURES, name); }

an::Avatar adventurer() {
    jage::core::json::Value v;
    std::string error;
    an::Avatar a;
    if (!an::load_json_file(fixture("adventurer.avatar.json"), v, error) || !an::avatar_from_json(v, a, error)) std::printf("    %s\n", error.c_str());
    return a;
}

// the Mannequin with its thighs and calves `legs` and its arms `arms` times as long, standing on the same floor
an::Avatar mannequin(float legs, float arms = 1) {
    jage::assets::Model m;
    std::string error;
    an::Skeleton rig;
    std::vector<int> joints;
    if (!an::load_model_file(fixture("ue5-mannequin/ue5-mannequin-tpose.gltf"), m, error) || !an::skeleton_from_model(m, 0, rig, joints, error)) std::printf("    %s\n", error.c_str());
    an::Pose model;
    rig.to_model(rig.rest, model);
    const float ankle = model[static_cast<std::size_t>(rig.find("foot_l"))].t.y;
    for (std::size_t b = 0; b < rig.size(); ++b) {
        const int p = rig.parents[b];
        const std::string& above = p >= 0 ? rig.names[static_cast<std::size_t>(p)] : rig.names[b];
        if (above.starts_with("upperarm_l") || above.starts_with("upperarm_r") || above.starts_with("lowerarm_")) rig.rest[b].t = an::mul(rig.rest[b].t, arms);
        if (above == "thigh_l" || above == "thigh_r" || above == "calf_l" || above == "calf_r") rig.rest[b].t = an::mul(rig.rest[b].t, legs);
    }
    rig.to_model(rig.rest, model);
    const auto pelvis = static_cast<std::size_t>(rig.find("pelvis"));
    const float sunk = ankle - model[static_cast<std::size_t>(rig.find("foot_l"))].t.y;
    const int up = rig.parents[pelvis];
    rig.rest[pelvis].t = an::add(rig.rest[pelvis].t, an::qrotate(an::qconj(up >= 0 ? model[static_cast<std::size_t>(up)].r : Quat{}), Vec3{0, sunk, 0}));
    an::Avatar a = an::auto_map(rig, *an::builtin_profile("humanoid"));
    a.name = "mannequin";
    return a;
}

an::ClipSource adventurer_take(const char* name) {
    jage::assets::Model m;
    std::string error;
    an::ClipSource out;
    if (!an::load_model_file(fixture("adventurer.glb"), m, error)) std::printf("    %s\n", error.c_str());
    for (std::size_t i = 0; i < m.clips.size(); ++i) if (m.clips[i].name == name && !an::clip_from_model(m, i, out, error)) std::printf("    %s\n", error.c_str());
    out.settings.loop = true;
    return out;
}
an::Clip packed(const an::ClipSource& s) { return an::compress(s); }

// A walk of our own on a mannequin: heel strike, flat sole and roll over the ball stand still on a ground that runs back at 1.15 m/s.
constexpr float kCycle = 32.0f / 30, kSpeed = 1.15f, kFlat = 0.08f, kHeelOff = 0.36f, kToeOff = 0.62f;
float eased(float u) { u = std::clamp(u, 0.0f, 1.0f); return u * u * (3 - 2 * u); }
float hermite(float a, float b, float va, float vb, float u) { const float w = u * u * (3 - 2 * u); return a * (1 - w) + b * w + va * u * (1 - u) * (1 - u) - vb * u * u * (1 - u); }
// degrees the toes point up at a phase from the heel strike on
float foot_pitch(float phase) {
    constexpr float at[] = {-0.12f, 0, kFlat, kHeelOff, 0.5f, kToeOff, 0.72f, 0.88f, 1, 1 + kFlat}, up[] = {8, 20, 0, 0, -18, -48, -44, 8, 20, 0};
    int k = 1;
    while (k < 8 && phase > at[k + 1]) ++k;
    const auto slope = [&](int i) { return up[i] == 0 ? 0.0f : (up[i + 1] - up[i - 1]) / (at[i + 1] - at[i - 1]); };
    const float h = at[k + 1] - at[k];
    return hermite(up[k], up[k + 1], slope(k) * h, slope(k + 1) * h, (phase - at[k]) / h);
}
// the ankle over the ground, the sole's middle under it at the strike
Vec3 ankle_at(float phase) {
    const auto rolled = [](float ph) {
        const Vec3 pivot{0, 0, ph < kFlat ? -0.04f : 0.13f};
        return an::add(pivot, an::qrotate(an::qaxis_angle(Vec3{1, 0, 0}, -foot_pitch(ph) / 57.29578f), an::sub(Vec3{0, 0.08f, 0}, pivot)));
    };
    if (phase <= kToeOff) return rolled(phase);
    const float rest = 1 - kToeOff, u = (phase - kToeOff) / rest, d = 0.002f;
    const Vec3 a = rolled(kToeOff), b = an::add(rolled(0), Vec3{0, 0, kSpeed * kCycle});
    const Vec3 va = an::mul(an::sub(a, rolled(kToeOff - d)), rest / d), vb = an::mul(an::sub(rolled(d), rolled(0)), rest / d);
    return {0, hermite(a.y, b.y, va.y, vb.y, u) + 0.5f * u * u * (1 - u) * (1 - u), hermite(a.z, b.z, va.z, vb.z, u)};
}

// an arm that puts its hand exactly on a place, the elbow towards `pole`
void reach(an::PoseSpace& space, const an::Pose& rest, int hand, Vec3 target, Quat turned, Vec3 pole) {
    const int lower = space.skeleton->parents[static_cast<std::size_t>(hand)], upper = space.skeleton->parents[static_cast<std::size_t>(lower)];
    const auto at = [&](const an::Pose& p, int b) { return p[static_cast<std::size_t>(b)]; };
    const Vec3 shoulder = at(space.model, upper).t, along = an::normalize(an::sub(target, shoulder));
    const Vec3 thick = an::sub(at(rest, lower).t, at(rest, upper).t), thin = an::sub(at(rest, hand).t, at(rest, lower).t);
    const float a = an::length(thick), b = an::length(thin), d = an::length(an::sub(target, shoulder));
    JAGE_CHECK(d < a + b);
    const float x = (d * d + a * a - b * b) / (2 * d), h = std::sqrt(std::max(0.0f, a * a - x * x));
    const Vec3 out = an::normalize(an::sub(pole, an::mul(along, an::dot(pole, along)))), elbow = an::add(shoulder, an::add(an::mul(along, x), an::mul(out, h)));
    space.set_model_rotation(upper, an::qmul(an::qfrom_to(thick, an::sub(elbow, shoulder)), at(rest, upper).r));
    space.set_model_rotation(lower, an::qmul(an::qfrom_to(thin, an::sub(target, elbow)), at(rest, lower).r));
    space.set_model_rotation(hand, turned);
}

enum class Arms { Swing, Rifle };
enum class Way { None, Root, Hips };  // what carries it
an::ClipSource gait(const an::Avatar& body, Arms how, Way way = Way::None) {
    const bool travels = way != Way::None;
    const an::Skeleton& rig = body.skeleton;
    an::Pose rest;
    rig.to_model(rig.rest, rest);
    const auto id = [&](const char* name) { return static_cast<std::size_t>(rig.find(name)); };
    const Vec3 up{0, 1, 0}, ahead{0, 0, 1}, side{1, 0, 0};
    const auto turn = [](Vec3 axis, float degrees) { return an::qaxis_angle(axis, degrees / 57.29578f); };
    an::ClipSource out;
    out.name = how == Arms::Rifle ? "RifleWalk" : "Walk";
    out.duration = kCycle;
    out.sample_rate = 30;
    out.settings.loop = true;
    for (const char* bone : {"root", "pelvis", "spine_02", "neck_01", "upperarm_l", "lowerarm_l", "hand_l", "upperarm_r", "lowerarm_r", "hand_r", "thigh_l", "calf_l", "foot_l", "ball_l", "thigh_r", "calf_r", "foot_r", "ball_r"}) {
        const bool root = std::string_view(bone) == "root", moves = root || std::string_view(bone) == "pelvis";
        if (root && way != Way::Root) continue;
        an::BoneCurves c;
        c.bone = bone;
        c.has_t = moves;
        c.has_r = !root;
        out.bones.push_back(std::move(c));
    }
    if (travels) out.root_bone = way == Way::Root ? "root" : "pelvis";
    const int frames = 32;
    for (int f = 0; f <= frames; ++f) {
        const float phase = static_cast<float>(f) / static_cast<float>(frames), wave = 6.2831853f * phase, stance = 6.2831853f * (phase - 0.06f);
        an::PoseSpace space{&rig, rig.rest, {}};
        const auto bend = [&](const char* bone, Quat q) {
            const std::size_t b = id(bone);
            const Quat above = rest[static_cast<std::size_t>(rig.parents[b])].r;
            space.local[b].r = an::qmul(an::qmul(an::qconj(above), an::qmul(q, above)), rig.rest[b].r);
        };
        const std::size_t pelvis = id("pelvis");
        const Quat above = rest[static_cast<std::size_t>(rig.parents[pelvis])].r;
        space.local[pelvis].t = an::add(rig.rest[pelvis].t, an::qrotate(an::qconj(above), Vec3{0.02f * sinf(stance), -0.045f - 0.018f * cosf(2 * stance), 0}));
        bend("pelvis", an::qmul(turn(up, -5 * cosf(wave)), turn(ahead, 3 * sinf(stance))));
        bend("spine_02", an::qmul(turn(up, 11 * cosf(wave)), an::qmul(turn(ahead, -3 * sinf(stance)), turn(side, 3))));
        bend("neck_01", an::qmul(turn(up, -6 * cosf(wave)), turn(side, -3)));
        const float swing = cosf(wave);
        bend("upperarm_l", an::qmul(turn(side, 22 * swing), turn(ahead, -78)));
        bend("upperarm_r", an::qmul(turn(side, -22 * swing), turn(ahead, 78)));
        bend("lowerarm_l", turn(up, -22 + 12 * swing));
        bend("lowerarm_r", turn(up, 22 + 12 * swing));
        if (travels) {
            const std::size_t carrier = way == Way::Root ? id("root") : pelvis;
            const Quat frame = carrier == pelvis ? above : Quat{};
            space.local[carrier].t = an::add(space.local[carrier].t, an::qrotate(an::qconj(frame), Vec3{0, 0, kSpeed * kCycle * phase}));
        }
        space.build();
        for (const bool left : {true, false}) {
            const float own = left ? phase : phase >= 0.5f ? phase - 0.5f : phase + 0.5f, pitch = foot_pitch(own);
            const std::size_t foot = id(left ? "foot_l" : "foot_r"), ball = id(left ? "ball_l" : "ball_r");
            Vec3 at = ankle_at(own);
            at.x = rest[foot].t.x;
            at.z += rest[foot].t.z + 0.30f - kSpeed * kCycle * own + (travels ? kSpeed * kCycle * phase : 0);
            const Quat sole = an::qmul(turn(side, -pitch), rest[foot].r);
            an::two_bone_ik(space, static_cast<int>(foot), at, &sole, Vec3{0, 0, 1}, 1);
            const float toes = own < kFlat ? pitch : 10 * (1 - cosf(pitch / 57.29578f)) + std::max(pitch, -12.0f) * eased((own - kToeOff) / 0.14f);
            space.local[ball].r = an::qmul(an::qconj(sole), an::qmul(turn(side, -toes), rest[ball].r));
        }
        if (how == Arms::Rifle) {
            const std::size_t chest = id("spine_05"), right = id("hand_r"), left = id("hand_l");
            const Quat lean = an::qmul(space.model[chest].r, an::qconj(rest[chest].r)), aim = an::qmul(lean, turn(up, 30 + 2 * sinf(wave)));
            const Vec3 grip = an::add(space.model[chest].t, an::qrotate(lean, Vec3{-0.13f, -0.08f + 0.01f * cosf(2 * wave), 0.17f}));
            const Vec3 fore = an::add(grip, an::qrotate(aim, Vec3{0, 0.02f, 0.28f}));
            const Quat hold_r = an::qmul(an::qmul(aim, turn(up, 80)), rest[right].r), hold_l = an::qmul(an::qmul(aim, turn(up, -70)), rest[left].r);
            reach(space, rest, static_cast<int>(right), grip, hold_r, Vec3{-0.6f, -0.8f, -0.2f});
            reach(space, rest, static_cast<int>(left), fore, hold_l, Vec3{0.6f, -0.8f, 0.0f});
        }
        const float t = kCycle * phase;
        for (an::BoneCurves& b : out.bones) {
            const an::Bone& l = space.local[id(b.bone.c_str())];
            const auto key = [&](an::Curve& c, float v) {
                const float before = c.keys.empty() ? v : c.keys.back().value, slope = c.keys.empty() ? 0 : (v - before) / (t - c.keys.back().time);
                if (!c.keys.empty()) c.keys.back().out_slope = slope;
                c.keys.push_back(an::CurveKey{t, v, slope, slope, false});
            };
            if (b.has_t) { key(b.t[0], l.t.x); key(b.t[1], l.t.y); key(b.t[2], l.t.z); }
            if (!b.has_r) continue;
            Quat q = l.r;
            if (f > 0 && an::qdot(q, Quat{b.r[0].keys.back().value, b.r[1].keys.back().value, b.r[2].keys.back().value, b.r[3].keys.back().value}) < 0) q = Quat{-q.x, -q.y, -q.z, -q.w};
            const float v[4] = {q.x, q.y, q.z, q.w};
            for (int k = 0; k < 4; ++k) key(b.r[k], v[k]);
        }
    }
    return out;
}

void print(const char* what, const an::ClipCheck& c, const an::Clip& clip) {
    std::printf("    %s: slip %.2f mm, below %.2f mm, above %.2f mm, grip off %.2f mm, turn %.2f x (%s), ground %.3f %.3f m/s, %u frames, %zu bytes\n", what, static_cast<double>(c.slip) * 1e3, static_cast<double>(c.below) * 1e3,
        static_cast<double>(c.above) * 1e3, static_cast<double>(c.off) * 1e3, static_cast<double>(c.turn), c.turn_slot.c_str(), static_cast<double>(c.ground.x), static_cast<double>(c.ground.z), clip.frames, clip.bytes());
    if (c.contacts.size() < 24) for (const an::ContactCheck& r : c.contacts) std::printf("      %s %.3f-%.3f slip %.2f low %.2f high %.2f off %.2f mm\n", an::contact_name(r.contact).c_str(), static_cast<double>(r.contact.from), static_cast<double>(r.contact.to),
        static_cast<double>(r.slip) * 1e3, static_cast<double>(r.low) * 1e3, static_cast<double>(r.high) * 1e3, static_cast<double>(r.off) * 1e3);
}

// a loop's laps behind one another as one clip that plays once
an::ClipSource laps(an::ClipSource clip, int count) {
    const float lap = clip.duration;
    const auto repeat = [&](an::Curve& c, bool goes_on) {
        const std::vector<an::CurveKey> one = c.keys;
        const float far = goes_on && !one.empty() ? one.back().value - one.front().value : 0;
        for (int n = 1; n < count; ++n) for (std::size_t k = 1; k < one.size(); ++k) { an::CurveKey key = one[k]; key.time += lap * static_cast<float>(n); key.value += far * static_cast<float>(n); c.keys.push_back(key); }
    };
    for (an::BoneCurves& b : clip.bones) { for (an::Curve& c : b.t) repeat(c, true); for (an::Curve& c : b.r) repeat(c, false); }
    clip.duration = lap * static_cast<float>(count);
    clip.settings.loop = false;
    return clip;
}

struct Carried { an::Clip before, after; an::SolveReport report; an::ClipSource source; };
Carried carried(const an::Clip& clip, const an::Avatar& from, const an::Avatar& to, const an::SolveSettings& settings = {}) {
    Carried c;
    c.before = packed(an::bake_retargeted(clip, from, to));
    c.source = an::carry_clip(clip, from, to, settings, c.report);
    c.after = packed(c.source);
    print("before", c.report.before, c.before);
    print("after", c.report.after, c.after);
    for (const an::SolveRemark& r : c.report.remarks) std::printf("      ! %s\n", r.text.c_str());
    return c;
}
// degrees between a loop's first and last pose, the way taken off
float seam(const an::Clip& clip, const an::Avatar& body) {
    const an::ClipBinding bind = an::bind_clip(clip, body.skeleton);
    an::Pose first = body.skeleton.rest, last = body.skeleton.rest;
    an::sample_to_end(clip, bind, 0, first);
    an::sample_to_end(clip, bind, clip.duration, last);
    float worst = 0;
    for (std::size_t b = 0; b < first.size(); ++b) worst = std::max(worst, an::qangle(an::qmul(an::qconj(first[b].r), last[b].r)) * 57.29578f);
    return worst;
}
const an::Contact* contact(const std::vector<an::Contact>& contacts, std::string_view name) {
    for (const an::Contact& c : contacts) if (an::contact_name(c) == name) return &c;
    return nullptr;
}
}  // namespace

JAGE_TEST(contacts, a_walk_shows_where_heel_ball_and_hands_stand) {
    const an::Avatar body = mannequin(1);
    const std::vector<an::Contact> walk = an::find_contacts(packed(gait(body, Arms::Swing)), body);
    JAGE_CHECK(walk.size() == 4);  // no hand holds anything
    constexpr float frame = 1.5f / 30;
    const auto stands = [&](const char* name, float from, float to) {
        const an::Contact* c = contact(walk, name);
        JAGE_CHECK(c != nullptr);
        if (c != nullptr) JAGE_CHECK(std::fabs(c->from - from) < frame && std::fabs(c->to - to) < frame);
    };
    stands("foot.L heel", 0, kHeelOff * kCycle);
    stands("foot.L ball", kFlat * kCycle, kToeOff * kCycle);
    stands("foot.R heel", 0.5f * kCycle, (0.5f + kHeelOff) * kCycle);
    stands("foot.R ball", (0.5f + kFlat) * kCycle, (kToeOff - 0.5f) * kCycle);  // over the loop's end
    const Vec3 ground = an::ground_speed(packed(gait(body, Arms::Swing)), body);
    JAGE_CHECK(std::fabs(ground.z - kSpeed) < 0.03f && std::fabs(ground.x) < 0.01f);

    const std::vector<an::Contact> rifle = an::find_contacts(packed(gait(body, Arms::Rifle)), body);
    const an::Contact* hold = contact(rifle, "hand.L on RightHand");
    JAGE_CHECK(hold != nullptr && hold->from == 0 && hold->to > kCycle - 0.001f);

    const an::Avatar small = adventurer();
    const an::ClipSource idle = adventurer_take("Idle");
    const std::vector<an::Contact> standing = an::find_contacts(packed(idle), small);
    JAGE_CHECK(standing.size() == 4);
    for (const an::Contact& c : standing) JAGE_CHECK(c.from == 0 && c.to >= idle.duration - 0.001f);
}

JAGE_TEST(contacts, a_walk_keeps_its_planted_feet_on_shorter_and_longer_legs) {
    const an::Avatar own = mannequin(1);
    for (const Way way : {Way::None, Way::Root, Way::Hips}) {
        const bool travels = way != Way::None;
        const an::Clip clip = packed(gait(own, Arms::Swing, way));
        for (const float legs : {0.7f, 1.2f}) {
            const an::Avatar body = mannequin(legs);
            const Carried c = carried(clip, own, body);
            JAGE_CHECK(c.report.before.slip > 0.015f && std::max(c.report.before.below, c.report.before.above) > 0.01f);  // the plain bake
            JAGE_CHECK(c.report.after.slip < 0.001f && c.report.after.below < 0.001f && c.report.after.above < 0.001f);
            JAGE_CHECK(c.report.after.turn <= 1.1f && c.report.met());
            JAGE_CHECK(seam(c.after, body) < 0.05f);
            // shorter legs take shorter steps, and the way goes with them
            const float speed = travels ? c.after.motion.back().position.z / c.after.duration : c.report.after.ground.z;
            JAGE_CHECK(std::fabs(speed / kSpeed - (0.93f * legs + 0.08f * (1 - legs)) / 0.93f) < 0.06f);
        }
    }
}

JAGE_TEST(contacts, a_rifle_stays_in_both_hands_on_other_arms_and_legs) {
    const an::Avatar own = mannequin(1);
    const an::Clip clip = packed(gait(own, Arms::Rifle));
    for (const auto& [legs, arms] : {std::pair{0.7f, 0.9f}, {1.2f, 1.15f}}) {
        const Carried c = carried(clip, own, mannequin(legs, arms));
        JAGE_CHECK(c.report.before.off > 0.02f);  // the plain bake
        JAGE_CHECK(c.report.after.off < 0.002f && c.report.after.slip < 0.001f);
        JAGE_CHECK(c.report.after.turn <= 1.1f && c.report.met());
    }
}

JAGE_TEST(contacts, a_clip_of_another_rig_stands_flat_on_the_floor) {
    const an::Avatar small = adventurer(), body = mannequin(1);
    const Carried c = carried(packed(adventurer_take("Idle")), small, body);
    JAGE_CHECK(c.report.before.above > 0.05f);  // the plain bake stands on its heels
    JAGE_CHECK(c.report.after.above < 0.001f && c.report.after.below < 0.001f && c.report.after.slip < 0.001f);
}

JAGE_TEST(contacts, a_place_out_of_reach_is_named_and_the_others_stand) {
    const an::Avatar body = mannequin(1);
    for (const auto& [limb, by, name] : {std::tuple{"hand.L", Vec3{1.6f, 0, 0}, "hand.L on RightHand"}, {"foot.L", Vec3{2.4f, 0, 0}, "foot.L heel"}}) {
        const an::Clip clip = packed(gait(body, Arms::Rifle));
        const std::vector<an::Contact> contacts = an::find_contacts(clip, body);
        an::SolveSettings far;
        for (const std::size_t c : an::contacts_named(contacts, limb, 0.2f)) far.moves.push_back({c, by});
        JAGE_CHECK(!far.moves.empty());
        an::SolveReport report;
        const an::Clip out = packed(an::solve_clip(clip, body, far, report));
        print(limb, report.after, out);
        for (const an::SolveRemark& r : report.remarks) std::printf("      ! %s\n", r.text.c_str());
        JAGE_CHECK(std::any_of(report.remarks.begin(), report.remarks.end(), [&](const an::SolveRemark& r) { return r.kind == an::SolveRemark::Kind::Contact && r.name == name && r.amount > 0.05f; }));
        for (const an::ContactCheck& c : report.after.contacts) if (c.contact.limb == "R") JAGE_CHECK(c.slip < 0.001f);
    }
}

JAGE_TEST(contacts, steps_keep_the_places_of_the_source_when_asked) {
    const an::Avatar own = mannequin(1);
    an::SolveSettings kept;
    kept.places = an::Places::Kept;
    for (const float legs : {0.85f, 1.2f}) {
        const Carried c = carried(packed(gait(own, Arms::Swing)), own, mannequin(legs), kept);
        JAGE_CHECK(std::fabs(c.report.after.ground.z - kSpeed) < 0.005f && c.report.after.slip < 0.001f && c.report.after.below < 0.001f);
    }
}

JAGE_TEST(contacts, a_step_a_grip_and_the_end_move_on_the_own_body) {
    const an::Avatar body = mannequin(1);
    const auto place = [&](const an::Clip& clip, const an::Contact& c, float time, Vec3 local) {
        const an::ClipBinding bind = an::bind_clip(clip, body.skeleton);
        an::Pose pose = body.skeleton.rest, model;
        an::sample_to_end(clip, bind, time, pose);
        body.skeleton.to_model(pose, model);
        const an::Bone& b = model[static_cast<std::size_t>(body.bone_of(c.limb.empty() ? "Hips" : c.limb == "L" ? "LeftFoot" : "RightFoot"))];
        return an::add(b.t, an::qrotate(b.r, local));
    };
    // how far the hips have turned at the end, in degrees
    const auto facing = [&](const an::Clip& clip) {
        const an::ClipBinding bind = an::bind_clip(clip, body.skeleton);
        an::Pose pose = body.skeleton.rest, first, last;
        an::sample_to_end(clip, bind, 0, pose);
        body.skeleton.to_model(pose, first);
        an::sample_to_end(clip, bind, clip.duration, pose);
        body.skeleton.to_model(pose, last);
        const auto h = static_cast<std::size_t>(body.bone_of("Hips"));
        const Vec3 ahead = an::qrotate(an::qmul(last[h].r, an::qconj(first[h].r)), Vec3{0, 0, 1});
        return std::atan2(ahead.x, ahead.z) * 57.29578f;
    };
    // three steps that travel: the second left one 8 cm further out, everything else where it was
    an::SolveReport report;
    for (const Way way : {Way::Root, Way::Hips}) {
        const an::Clip clip = packed(laps(gait(body, Arms::Swing, way), 2));
        const std::vector<an::Contact> contacts = an::find_contacts(clip, body);
        an::SolveSettings step;
        const float flat = kCycle * 1.2f;
        for (const std::size_t c : an::contacts_named(contacts, "foot.L", flat)) step.moves.push_back({c, {0.08f, 0, 0}});
        JAGE_CHECK(step.moves.size() == 2);
        const an::Clip moved = packed(an::solve_clip(clip, body, step, report));
        print("moved step", report.after, moved);
        for (const an::SolveRemark& r : report.remarks) std::printf("      ! %s\n", r.text.c_str());
        JAGE_CHECK(report.met() && report.after.slip < 0.001f);
        const an::Contact left{"L", an::ContactPart::Heel, 0, 0, ""}, right{"R", an::ContactPart::Heel, 0, 0, ""};
        const Vec3 by = an::sub(place(moved, left, flat, {}), place(clip, left, flat, {}));
        std::printf("    by %.4f %.4f %.4f\n", static_cast<double>(by.x), static_cast<double>(by.y), static_cast<double>(by.z));
        JAGE_CHECK(std::fabs(by.x - 0.08f) < 0.002f && std::fabs(by.z) < 0.002f);
        JAGE_CHECK(an::length(an::sub(place(moved, left, kCycle * 0.2f, {}), place(clip, left, kCycle * 0.2f, {}))) < 0.002f);
        JAGE_CHECK(an::length(an::sub(place(moved, right, kCycle * 0.7f, {}), place(clip, right, kCycle * 0.7f, {}))) < 0.002f);

        // the end point half a metre further and 30 degrees round: the feet still stand
        an::SolveSettings end;
        end.end = {0, 0, 0.3f};
        end.end_turn = 30;
        const an::Clip bent = packed(an::solve_clip(clip, body, end, report));
        print("moved end", report.after, bent);
        for (const an::SolveRemark& r : report.remarks) std::printf("      ! %s\n", r.text.c_str());
        JAGE_CHECK(report.after.slip < 0.001f);
        const an::Contact hips{"", an::ContactPart::Heel, 0, 0, ""};
        const Vec3 gone = an::sub(an::sub(place(bent, hips, clip.duration, {}), place(bent, hips, 0, {})), an::sub(place(clip, hips, clip.duration, {}), place(clip, hips, 0, {})));
        std::printf("    ends %.3f %.3f %.3f off, turned %.2f, way %.3f\n", static_cast<double>(gone.x), static_cast<double>(gone.y), static_cast<double>(gone.z), static_cast<double>(facing(bent) - facing(clip)), static_cast<double>(report.way));
        JAGE_CHECK(an::length(an::sub(gone, Vec3{0, 0, 0.3f})) < 0.01f);
        JAGE_CHECK(std::fabs(facing(bent) - facing(clip) - 30) < 1);
    }

    // the grip 5 cm nearer on the rifle, in the right hand's frame
    const an::Clip rifle = packed(gait(body, Arms::Rifle));
    const std::vector<an::Contact> held = an::find_contacts(rifle, body);
    const an::ClipCheck was = an::check_clip({&rifle, &body}, held);
    an::SolveSettings grip;
    const std::vector<std::size_t> hand = an::contacts_named(held, "hand.L", 0.5f);
    JAGE_CHECK(hand.size() == 1);
    for (const std::size_t c : hand) grip.moves.push_back({c, {0.05f, 0, 0}});
    const an::Clip nearer = packed(an::solve_clip(rifle, body, grip, report));
    print("moved grip", report.after, nearer);
    const auto apart = [&](const an::Clip& of) {
        const an::ClipBinding bind = an::bind_clip(of, body.skeleton);
        an::Pose pose = body.skeleton.rest, model;
        an::sample_to_end(of, bind, 0.5f, pose);
        body.skeleton.to_model(pose, model);
        const an::Bone &r = model[static_cast<std::size_t>(body.bone_of("RightHand"))], &l = model[static_cast<std::size_t>(body.bone_of("LeftHand"))];
        return an::qrotate(an::qconj(r.r), an::sub(l.t, r.t));
    };
    JAGE_CHECK(an::length(an::sub(an::sub(apart(nearer), apart(rifle)), Vec3{0.05f, 0, 0})) < 0.002f);
    JAGE_CHECK(report.after.slip < was.slip);
}

JAGE_TEST(contacts, contacts_are_the_markers_foot_lock_reads) {
    std::vector<an::ClipMarker> markers{{0.2f, "footstep"}, {0.3f, "plant.L"}};
    const std::vector<an::Contact> contacts{{"L", an::ContactPart::Heel, 0.1f, 0.4f, ""}, {"L", an::ContactPart::Ball, 0.1f, 0.4f, ""}, {"R", an::ContactPart::Heel, 0.6f, 0.9f, ""}, {"R", an::ContactPart::Ball, 0.7f, 0.05f, ""},
        {"L", an::ContactPart::Palm, 0, 1, "RightHand"}, {"R", an::ContactPart::Palm, 0.2f, 0.5f, ""}};
    an::set_contacts(markers, contacts, 1, true);
    const auto count = [&](std::string_view name) { return std::count_if(markers.begin(), markers.end(), [&](const an::ClipMarker& m) { return m.name == name; }); };
    JAGE_CHECK(count("footstep") == 1 && count("plant.L") == 1 && count("lift.L") == 1 && count("plant.R") == 1 && count("lift.R") == 1);
    JAGE_CHECK(count("plant.ball.R") == 1 && count("hold.L:RightHand") == 1 && count("hold.R") == 1 && count("free.R") == 1);
    const std::vector<an::Contact> read = an::contacts_of(markers, 1, true);
    JAGE_CHECK(read.size() == contacts.size());
    for (const an::Contact& c : contacts) JAGE_CHECK(std::find(read.begin(), read.end(), c) != read.end());
    an::set_contacts(markers, {}, 1, true);
    JAGE_CHECK(markers.size() == 1 && !an::has_contact_markers(markers));
    // a foot with plant and lift alone stands on heel and ball
    JAGE_CHECK(an::contacts_of({{0.1f, "plant.L"}, {0.5f, "lift.L"}}, 1, false).size() == 2);
}

JAGE_TEST(contacts, an_import_finds_or_solves_contacts_only_when_asked) {
    const an::Avatar body = mannequin(1);
    const an::ClipSource take = gait(body, Arms::Swing);
    an::ClipSource off = take, find = take, solve = take;
    an::import_contacts(jage::assets::ModelContacts::Off, body.skeleton, "", off);
    an::import_contacts(jage::assets::ModelContacts::Find, body.skeleton, "", find);
    an::import_contacts(jage::assets::ModelContacts::Solve, body.skeleton, "", solve);
    const auto text = [](const an::ClipSource& c) { return jage::core::json::write(an::clip_to_json(c)); };
    JAGE_CHECK(text(off) == text(take));
    JAGE_CHECK(an::has_contact_markers(find.markers) && find.markers.size() == solve.markers.size());
    find.markers.clear();
    JAGE_CHECK(text(find) == text(take));
    const an::Clip was = packed(take), is = packed(solve);
    const std::vector<an::Contact> contacts = an::contacts_of(is.markers, is.duration, true);
    JAGE_CHECK(an::check_clip({&was, &body}, contacts).slip > 0.0015f && an::check_clip({&is, &body}, contacts).slip < 0.001f);
}

JAGE_TEST(contacts, the_import_packs_the_solved_take_at_its_chosen_rate) {
    const an::Avatar body = mannequin(1);
    auto take = gait(body, Arms::Swing);
    take.sample_rate = 60;
    take.sample_rate_source = an::SampleRateSource::Source;
    an::import_contacts(jage::assets::ModelContacts::Solve, body.skeleton, "", take);
    const auto clip = packed(take);
    JAGE_CHECK(an::has_contact_markers(clip.markers));
    JAGE_CHECK(clip.sample_rate == 60 && clip.frames == 65 && clip.sample_rate_source == an::SampleRateSource::Source);
}

JAGE_TEST(contacts, a_report_measures_the_clip_it_was_given) {
    const an::Avatar own = mannequin(1), body = mannequin(0.7f);
    const Carried c = carried(packed(gait(own, Arms::Swing)), own, body);
    an::SolveReport again;
    (void)an::solve_clip(c.after, body, {}, again);
    JAGE_CHECK(std::fabs(again.before.slip - c.report.after.slip) < 1e-6f);
    JAGE_CHECK(std::fabs(again.before.below - c.report.after.below) < 1e-6f);
}

JAGE_TEST(contacts, the_same_clip_gives_the_same_bytes) {
    const an::Avatar own = mannequin(1), body = mannequin(0.7f, 0.9f);
    const an::Clip clip = packed(gait(own, Arms::Rifle));
    an::SolveReport report;
    const std::vector<std::uint8_t> one = an::serialize_clip(packed(an::carry_clip(clip, own, body, {}, report))), two = an::serialize_clip(packed(an::carry_clip(clip, own, body, {}, report)));
    JAGE_CHECK(one == two);
    std::uint64_t hash = 14695981039346656037ULL;
    for (const std::uint8_t b : one) hash = (hash ^ b) * 1099511628211ULL;
    std::printf("    %zu bytes, hash %016llx\n", one.size(), static_cast<unsigned long long>(hash));
    // the bytes of every machine; a change of the solve or of the clip format sets them anew
    JAGE_CHECK(one.size() == 18417 && hash == 0xa65426c7404810fbULL);
}

JAGE_TEST(contacts, five_seconds_of_walk_solve_in_seconds) {
    const an::Avatar own = mannequin(1), body = mannequin(0.7f);
    const an::Clip clip = packed(laps(gait(own, Arms::Swing), 5));
    const auto began = std::chrono::steady_clock::now();
    const Carried c = carried(clip, own, body);
    std::printf("    %.2f s of clip, %zu bones, %d unknowns, %d steps in %.2f s\n", static_cast<double>(clip.duration), c.source.bones.size(), c.report.unknowns, c.report.steps, std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
    JAGE_CHECK(c.report.after.slip < 0.001f && c.report.met());
}

JAGE_TEST(contacts, tracks_of_bones_the_rig_lacks_stay_in_the_clip) {
    const an::Avatar body = mannequin(1);
    an::ClipSource take = gait(body, Arms::Swing);
    an::BoneCurves prop;
    prop.bone = "Weapon";
    prop.has_t = prop.has_r = prop.has_s = true;
    const float turn[2][4] = {{0, 0, 0, 1}, {0, 0.6f, 0, 0.8f}};
    for (int k = 0; k < 2; ++k) {
        const float t = k == 0 ? 0 : take.duration, slope = 1 / take.duration;
        for (int c = 0; c < 3; ++c) { prop.t[c].keys.push_back(an::CurveKey{t, static_cast<float>(k * (c + 1)), slope * static_cast<float>(c + 1), slope * static_cast<float>(c + 1), false}); prop.s[c].keys.push_back(an::CurveKey{t, 1 + static_cast<float>(k), slope, slope, false}); }
        for (int c = 0; c < 4; ++c) prop.r[c].keys.push_back(an::CurveKey{t, turn[k][c], (turn[1][c] - turn[0][c]) * slope, (turn[1][c] - turn[0][c]) * slope, false});
    }
    take.bones.push_back(prop);
    an::Skeleton thing;
    thing.names = {"Weapon"};
    thing.parents = {-1};
    thing.rest.resize(1);
    const an::Clip was = packed(take);
    an::SolveReport report;
    const an::Clip is = packed(an::solve_clip(was, body, {}, report));
    JAGE_CHECK(std::find(is.bones.begin(), is.bones.end(), "Weapon") != is.bones.end());
    for (const float at : {0.0f, 0.3f, 0.7f, 1.0f}) {
        an::Pose a = thing.rest, b = thing.rest;
        an::sample_to_end(was, an::bind_clip(was, thing), at * was.duration, a);
        an::sample_to_end(is, an::bind_clip(is, thing), at * was.duration, b);
        JAGE_CHECK(an::length(an::sub(a[0].t, b[0].t)) < 0.002f && an::length(an::sub(a[0].s, b[0].s)) < 0.002f && an::qangle(an::qmul(an::qconj(a[0].r), b[0].r)) < 0.02f);
    }
}

JAGE_TEST(contacts, a_long_clip_costs_what_its_length_costs) {
    const an::Avatar own = mannequin(1), body = mannequin(0.7f);
    const int counts[2] = {jage::test::sanitized() ? 9 : 19, jage::test::sanitized() ? 18 : 56};
    double each[2] = {0, 0};
    int unknowns[2] = {0, 0};
    for (int k = 0; k < 2; ++k) {
        const an::Clip clip = packed(laps(gait(own, Arms::Swing), counts[k]));
        const auto began = std::chrono::steady_clock::now();
        const Carried c = carried(clip, own, body);
        const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
        each[k] = static_cast<double>(c.report.steps) / static_cast<double>(clip.duration);
        unknowns[k] = c.report.unknowns;
        std::printf("    %.1f s of clip in %.1f s, %d unknowns, %d steps\n", static_cast<double>(clip.duration), took, c.report.unknowns, c.report.steps);
        JAGE_CHECK(c.report.after.slip < 0.001f && c.report.after.below < 0.001f && c.report.met());
    }
    JAGE_CHECK(each[1] < 1.2 * each[0] && unknowns[1] < 1.2 * unknowns[0]);

    // the pieces of a loop meet over its seam as they do inside
    an::ClipSource round = laps(gait(own, Arms::Swing), 10);
    round.settings.loop = true;
    const Carried c = carried(packed(round), own, body);
    JAGE_CHECK(c.report.after.slip < 0.001f && c.report.met() && seam(c.after, body) < 0.1f);
    const auto hips = [&](std::size_t frame) {
        an::Pose pose = body.skeleton.rest, model;
        an::sample_to_end(c.after, an::bind_clip(c.after, body.skeleton), c.after.duration * static_cast<float>(frame) / static_cast<float>(c.after.frames - 1), pose);
        body.skeleton.to_model(pose, model);
        return model[static_cast<std::size_t>(body.bone_of("Hips"))].t;
    };
    const Vec3 in = an::sub(hips(c.after.frames - 1), hips(c.after.frames - 3)), on = an::sub(hips(2), hips(0));
    std::printf("    over the seam the hips change their step by %.3f mm\n", static_cast<double>(an::length(an::sub(on, in))) * 1e3);
    JAGE_CHECK(an::length(an::sub(on, in)) < 0.0022f);
}

JAGE_TEST(contacts, a_clip_the_solve_does_not_take_is_carried_and_says_why) {
    const an::Avatar own = mannequin(1), body = mannequin(0.7f);
    const auto why = [](const an::SolveReport& r) { return !r.remarks.empty() && r.remarks[0].kind == an::SolveRemark::Kind::Clip ? r.remarks[0].text : std::string(); };
    const auto text = [](const an::ClipSource& c) { return jage::core::json::write(an::clip_to_json(c)); };
    an::SolveReport report;
    an::SolveSettings settings;
    const an::Clip walk = packed(gait(own, Arms::Swing));
    settings.longest = 1;
    const an::ClipSource plain = an::carry_clip(walk, own, body, settings, report);
    std::printf("    %s\n", why(report).c_str());
    JAGE_CHECK(why(report).find(" s long") != std::string::npos && !report.met() && report.unknowns == 0 && text(plain) == text(an::bake_retargeted(walk, own, body)));

    an::ClipSource pose = gait(own, Arms::Swing);
    pose.duration = 0;
    pose.settings.loop = false;
    for (an::BoneCurves& b : pose.bones) { for (an::Curve& c : b.t) c.keys.resize(std::min<std::size_t>(c.keys.size(), 1)); for (an::Curve& c : b.r) c.keys.resize(std::min<std::size_t>(c.keys.size(), 1)); }
    (void)an::carry_clip(packed(pose), own, body, {}, report);
    std::printf("    %s\n", why(report).c_str());
    JAGE_CHECK(!why(report).empty());

    an::ClipSource slow = gait(own, Arms::Swing);
    const float stretch = 601 / slow.duration;
    for (an::BoneCurves& b : slow.bones) { for (an::Curve& c : b.t) for (an::CurveKey& k : c.keys) k.time *= stretch; for (an::Curve& c : b.r) for (an::CurveKey& k : c.keys) k.time *= stretch; }
    slow.duration = 601;
    slow.sample_rate = 2;
    an::ClipSource kept = slow;
    an::import_contacts(jage::assets::ModelContacts::Solve, own.skeleton, "", kept);
    kept.markers = slow.markers;
    JAGE_CHECK(text(kept) == text(slow));
}

namespace {
an::Skeleton joint_chain(float length, bool helpers) {
    an::Skeleton rig;
    const auto joint = [&](int parent, const std::string& name, Vec3 offset) {
        rig.parents.push_back(parent);
        rig.names.push_back(name);
        rig.rest.push_back(an::Bone{offset, {}, {1, 1, 1}});
        return static_cast<int>(rig.size()) - 1;
    };
    const int hips = joint(-1, "hips", {0, 1, 0});
    const int spine = joint(hips, "spine", {0, 0.45f, 0});
    const int neck = joint(spine, "neck_01", {0, 0.07f, 0});
    const int top = joint(neck, "neck_02", {0, 0.06f, 0});
    if (helpers) joint(top, "neck_roll", {0, 0.03f, 0});
    joint(top, "head", {0, 0.09f, 0});
    for (const float x : {1.0f, -1.0f}) {
        const std::string side = x > 0 ? "_l" : "_r";
        const int thigh = joint(hips, "thigh" + side, {0.1f * x, 0, 0});
        if (helpers) joint(thigh, "thigh_twist" + side, {0, -0.23f, 0});
        const int calf = joint(thigh, "calf" + side, {0, -0.46f, 0});
        if (helpers) joint(calf, "calf_twist" + side, {0, -0.23f, 0});
        int foot = joint(calf, "foot" + side, {0, -0.46f, 0});
        if (helpers) foot = joint(foot, "pivot" + side, {});
        const int ball = joint(foot, "ball" + side, {0, -0.08f, length});
        joint(ball, "toe_tip" + side, {0, 0, 0.07f});
        const int shoulder = joint(spine, "clavicle" + side, {0.07f * x, 0, 0});
        int upper = joint(shoulder, "upperarm" + side, {0.12f * x, 0, 0});
        if (helpers) upper = joint(upper, "upperarm_twist" + side, {0.14f * x, 0, 0});
        int lower = joint(upper, "lowerarm" + side, {(helpers ? 0.14f : 0.28f) * x, 0, 0});
        if (helpers) lower = joint(lower, "link" + side, {0.13f * x, 0, 0});
        const int hand = joint(lower, "hand" + side, {(helpers ? 0.13f : 0.26f) * x, 0, 0});
        joint(hand, "index" + side, {0.09f * x, 0, 0.03f});
        joint(hand, "middle" + side, {0.10f * x, 0, 0});
    }
    return rig;
}

an::Clip squat() {
    an::ClipSource take;
    take.duration = 1;
    take.name = "Squat";
    for (const char* name : {"hips", "thigh_l", "calf_l", "foot_l", "ball_l", "thigh_r", "calf_r", "foot_r", "ball_r"}) {
        an::BoneCurves b;
        b.bone = name;
        b.has_t = b.bone == "hips";
        b.has_r = !b.has_t;
        for (int i = 0; i <= 30; ++i) {
            const float t = static_cast<float>(i) / 30, bend = 0.9f * t, pitch = 0.42f * t;
            const auto turn = [](float angle) { return an::qaxis_angle({1, 0, 0}, angle); };
            if (b.has_t) {
                const Vec3 off = an::qrotate(turn(pitch), {0, -0.08f, 0.16f});
                b.t[0].keys.push_back({t, 0});
                b.t[1].keys.push_back({t, 0.92f * cosf(bend) - off.y});
                b.t[2].keys.push_back({t, 0.16f - off.z});
            } else {
                const Quat q = turn(b.bone.starts_with("thigh") ? -bend : b.bone.starts_with("calf") ? 2 * bend : b.bone.starts_with("foot") ? pitch - bend : -pitch);
                b.r[0].keys.push_back({t, q.x});
                b.r[1].keys.push_back({t, 0});
                b.r[2].keys.push_back({t, 0});
                b.r[3].keys.push_back({t, q.w});
            }
        }
        take.bones.push_back(std::move(b));
    }
    an::set_contacts(take.markers, {{"L", an::ContactPart::Ball, 0, 1, {}}, {"R", an::ContactPart::Ball, 0, 1, {}}}, 1, false);
    return packed(take);
}
}  // namespace

JAGE_TEST(rigs, helpers_leave_the_main_chains_and_the_ball_in_their_slots) {
    const auto& profile = *an::builtin_profile("humanoid");
    const auto plain = an::auto_map(joint_chain(0.16f, false), profile);
    const auto rig = joint_chain(0.16f, true);
    const auto body = an::auto_map(rig, profile);
    JAGE_CHECK(body.issues.empty() && body.map.size() == plain.map.size());
    JAGE_CHECK(body.bone_of("Head") == rig.find("head") && body.bone_of("Neck") == rig.find("neck_01"));
    JAGE_CHECK(body.bone_of("LeftToes") == rig.find("ball_l") && body.bone_of("RightToes") == rig.find("ball_r"));
    for (const auto& b : plain.map) {
        const int got = body.bone_of(b.slot);
        std::printf("    %s: %s (expected %s)\n", b.slot.c_str(), got < 0 ? "-" : rig.names[static_cast<std::size_t>(got)].c_str(), b.bone.c_str());
        JAGE_CHECK(got == rig.find(b.bone));
    }
}

JAGE_TEST(contacts, the_ball_stays_on_the_floor_through_a_squat_with_raised_heels) {
    const auto& profile = *an::builtin_profile("humanoid");
    const auto source = an::auto_map(joint_chain(0.16f, false), profile);
    const auto body = an::auto_map(joint_chain(0.23f, true), profile);
    const auto& rig = body.skeleton;
    an::SolveReport report;
    const auto clip = packed(an::carry_clip(squat(), source, body, {}, report));
    const auto bind = an::bind_clip(clip, rig);
    float error = 0, low = 1, lift = 0;
    for (int i = 0; i <= 60; ++i) {
        an::Pose pose = rig.rest, model;
        an::sample_to_end(clip, bind, static_cast<float>(i) / 60, pose);
        rig.to_model(pose, model);
        for (const char* name : {"ball_l", "ball_r"}) {
            const float y = model[static_cast<std::size_t>(rig.find(name))].t.y;
            error = std::max(error, std::fabs(y));
            low = std::min(low, y);
        }
        const float ankle = model[static_cast<std::size_t>(rig.find("foot_l"))].t.y;
        lift = std::max(lift, ankle - 0.08f);
        if (i == 60) for (const char* name : {"hips", "thigh_l", "calf_l", "foot_l", "ball_l", "toe_tip_l"}) {
            const Vec3 p = model[static_cast<std::size_t>(rig.find(name))].t;
            std::printf("    %s y %.6f z %.6f\n", name, static_cast<double>(p.y), static_cast<double>(p.z));
        }
    }
    std::printf("    ball error %.3f mm, reported depth %.3f mm\n", 1000.0 * static_cast<double>(error), 1000.0 * static_cast<double>(report.after.below));
    JAGE_CHECK(lift > 0.04f && error <= 0.003f);
    JAGE_CHECK(report.after.feet.size() == 2 && report.before.feet.size() == 2);
    for (const auto& foot : report.after.feet) {
        JAGE_CHECK(foot.mapped_ball && foot.ankle_low > 0.07f);
        JAGE_CHECK(std::fabs(foot.ball_low - low) < 0.0001f);
    }
    const auto json = an::check_to_json(report.after);
    JAGE_CHECK(json.find("feet") != nullptr && json.find("feet")->as_array().size() == 2);
    JAGE_CHECK(report.after.below >= -low - 0.0001f);
}


JAGE_TEST(rigs, a_doubtful_slot_names_both_candidates_until_locked) {
    auto rig = joint_chain(0.16f, true);
    rig.names.push_back("ball_02_l");
    rig.parents.push_back(rig.find("pivot_l"));
    rig.rest.push_back(an::Bone{{0, -0.08f, 0.15f}});
    rig.names.push_back("tip_02_l");
    rig.parents.push_back(rig.find("ball_02_l"));
    rig.rest.push_back(an::Bone{{0, 0, 0.07f}});
    const auto& profile = *an::builtin_profile("humanoid");
    auto body = an::auto_map(rig, profile);
    JAGE_CHECK(body.issues.size() == 1 && body.issues.front().find("LeftToes: doubtful, chose ball_l, second best ball_02_l") != std::string::npos);
    for (auto& b : body.map) if (b.slot == "LeftToes") { b.bone = "ball_02_l"; b.locked = true; }
    const auto locked = an::auto_map(rig, profile, &body);
    JAGE_CHECK(locked.issues.empty() && locked.bone_of("LeftToes") == rig.find("ball_02_l"));
    JAGE_CHECK(an::check_rig(rig, profile, &body).ok);
}

JAGE_TEST(rigs, unnamed_links_on_the_limb_leave_the_elbow_and_the_ball_in_place) {
    auto rig = joint_chain(0.16f, true);
    const int elbow = rig.find("lowerarm_l"), hand = rig.find("hand_l"), foot = rig.find("foot_l"), ball = rig.find("ball_l");
    for (std::size_t i = 0; i < rig.size(); ++i) rig.names[i] = "joint" + std::to_string(i);
    const auto body = an::auto_map(rig, *an::builtin_profile("humanoid"));
    JAGE_CHECK(body.bone_of("LeftLowerArm") == elbow && body.bone_of("LeftHand") == hand);
    JAGE_CHECK(body.bone_of("LeftFoot") == foot && body.bone_of("LeftToes") == ball);
}

namespace {
an::Avatar roll_chain() {
    auto rig = joint_chain(0.16f, false);
    for (const auto& [start, end] : {std::pair{"thigh_l", "calf_l"}, {"calf_l", "foot_l"}, {"upperarm_l", "lowerarm_l"}, {"lowerarm_l", "hand_l"}}) {
        const int parent = rig.find(start);
        const Vec3 axis = rig.rest[static_cast<std::size_t>(rig.find(end))].t;
        for (int i = 1; i <= 3; ++i) {
            rig.parents.push_back(parent);
            rig.names.push_back(std::string(start) + "_twist_" + std::to_string(i));
            rig.rest.push_back(an::Bone{an::mul(axis, static_cast<float>(i) / 3)});
        }
    }
    return an::auto_map(rig, *an::builtin_profile("humanoid"));
}

an::Clip held_turns(const std::vector<std::pair<std::string, Quat>>& turns) {
    an::ClipSource take;
    take.duration = 0.4f;
    for (const auto& [name, q] : turns) {
        an::BoneCurves b;
        b.bone = name;
        b.has_r = true;
        const float v[] = {q.x, q.y, q.z, q.w};
        for (int i = 0; i < 4; ++i) b.r[i].keys = {{0, v[i]}, {take.duration, v[i]}};
        take.bones.push_back(std::move(b));
    }
    return packed(take);
}
}  // namespace

JAGE_TEST(twist, a_helper_at_the_knee_or_elbow_belongs_to_the_bone_that_ends_there) {
    const auto body = roll_chain();
    const auto& rig = body.skeleton;
    constexpr float deg = 57.29578f;
    const auto bend = [](float angle) { return an::qaxis_angle({1, 0, 0}, angle / 57.29578f); };
    const auto seat = held_turns({{"thigh_l", bend(-49)}, {"calf_l", bend(98)}, {"foot_l", bend(-49)},
                                  {"lowerarm_l", an::qaxis_angle({0, 0, 1}, 98 / deg)}, {"hand_l", an::qaxis_angle({0, 1, 0}, 45 / deg)}});
    const auto clip = packed(an::bake_retargeted(seat, body, body));
    an::Pose pose = rig.rest;
    an::sample_to_end(clip, an::bind_clip(clip, rig), 0.2f, pose);
    JAGE_CHECK(std::fabs(an::qangle(pose[static_cast<std::size_t>(rig.find("calf_l"))].r) * deg - 98) < 0.1f);
    JAGE_CHECK(body.twists.size() == 12);
    for (const auto& t : body.twists) {
        const auto b = static_cast<std::size_t>(rig.find(t.bone));
        const int owner = rig.parents[b];
        const Vec3 axis = an::normalize(rig.rest[b].t);
        const Quat q = pose[b].r;
        const float swing = an::qangle(an::qmul(q, an::qconj(an::qtwist(q, axis)))) * deg;
        std::printf("    %s on %s, bend %.3f degrees\n", t.bone.c_str(), t.slot.c_str(), static_cast<double>(swing));
        JAGE_CHECK(body.bone_of(t.slot) == owner && swing < 1);
    }
}

JAGE_TEST(twist, a_hand_roll_is_shared_and_an_authored_helper_keeps_only_its_axial_turn) {
    const auto body = roll_chain();
    const auto& rig = body.skeleton;
    constexpr float deg = 57.29578f;
    const auto roll = [](float angle) { return an::qaxis_angle({1, 0, 0}, angle / 57.29578f); };
    const auto check = [&](const an::ClipSource& out, float middle) {
        an::Pose pose = rig.rest;
        const auto clip = packed(out);
        an::sample_to_end(clip, an::bind_clip(clip, rig), 0.2f, pose);
        for (int i = 1; i <= 3; ++i) {
            const auto b = static_cast<std::size_t>(rig.find("lowerarm_l_twist_" + std::to_string(i)));
            const Quat q = pose[b].r;
            const float expected = i == 2 ? middle : 30 * static_cast<float>(i);
            std::printf("    helper %d turn %.3f degrees, expected %.1f\n", i, static_cast<double>(an::qangle(q) * deg), static_cast<double>(expected));
            JAGE_CHECK(an::qangle(an::qmul(q, an::qconj(roll(expected)))) * deg < 0.2f);
        }
    };
    check(an::bake_retargeted(held_turns({{"hand_l", roll(90)}}), body, body), 60);
    const Quat authored = an::qmul(an::qaxis_angle({0, 1, 0}, 0.6f), roll(35));
    const auto source = held_turns({{"hand_l", roll(90)}, {"lowerarm_l_twist_2", authored}});
    check(an::bake_retargeted(source, body, body), 35);
    an::SolveReport report;
    check(an::carry_clip(source, body, body, {}, report), 35);
}
