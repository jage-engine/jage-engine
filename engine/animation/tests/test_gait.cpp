// An uneven gait worked out from an even one: the feet on the ground stand still, the bad leg carries less, and a figure without a wound is the clip's to the bit.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "matching_rig.hpp"
#include "jage/animation/gait.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/traversal.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace js = jage::core::json;
namespace sc = jage::scene;
namespace schema = jage::schema;

namespace {
constexpr double kTick = 1.0 / 60;
constexpr std::uint64_t kGraph = 0x91, kAvatar = 0x92, kStep = 0x93, kLimpTake = 0x94, kWound = 0x95, kWalkLayer = 0x97;

struct Leg { int thigh = 0, knee = 0, foot = 0; float down = 0; };  // `down`: the place in a cycle it comes down at
struct Rig { an::Skeleton bones; int hips = 1; std::vector<Leg> legs; };
Rig person() { return {matching_rig::biped(), 1, {{4, 5, 6, 0}, {7, 8, 9, 0.5f}}}; }
// Short legs, a long trunk, wide hips.
Rig stocky() {
    Rig r = person();
    r.bones.rest[1].t.y = 0.62f;
    r.bones.rest[2].t.y = 0.45f;
    for (const Leg& l : r.legs) {
        r.bones.rest[static_cast<std::size_t>(l.thigh)].t.x *= 1.8f;
        r.bones.rest[static_cast<std::size_t>(l.knee)].t.y = -0.34f;
        r.bones.rest[static_cast<std::size_t>(l.foot)].t.y = -0.28f;
    }
    return r;
}
Rig creature() {
    Rig r;
    r.bones.names = {"root", "Body", "Chest", "Head", "HindLeft", "HindLeftShin", "HindLeftPaw", "HindRight", "HindRightShin", "HindRightPaw",
                     "FrontLeft", "FrontLeftShin", "FrontLeftPaw", "FrontRight", "FrontRightShin", "FrontRightPaw"};
    r.bones.parents = {-1, 0, 1, 2, 1, 4, 5, 1, 7, 8, 2, 10, 11, 2, 13, 14};
    const auto at = [](float x, float y, float z) { return an::Bone{{x, y, z}, {}, {1, 1, 1}}; };
    r.bones.rest = {an::Bone{}, at(0, 0.7f, 0), at(0, 0, 0.7f), at(0, 0.25f, 0.3f), at(0.14f, 0, 0), at(0, -0.35f, 0), at(0, -0.35f, 0), at(-0.14f, 0, 0), at(0, -0.35f, 0), at(0, -0.35f, 0),
                    at(0.12f, 0, 0), at(0, -0.35f, 0), at(0, -0.35f, 0), at(-0.12f, 0, 0), at(0, -0.35f, 0), at(0, -0.35f, 0)};
    r.legs = {{4, 5, 6, 0}, {7, 8, 9, 0.5f}, {10, 11, 12, 0.25f}, {13, 14, 15, 0.75f}};
    return r;
}
struct Pace { float seconds = 1, stride = 1.1f, stays = 0.62f, lift = 0.1f; [[nodiscard]] float speed() const { return stride / seconds; } };
constexpr Pace kWalk{}, kRun{0.7f, 1.9f, 0.36f, 0.2f};

float part_of(float v) { return v - std::floor(v); }
// A clip in place whose feet go back at the figure's speed while they stand.
an::Clip stepping(const Rig& r, const char* name, const Pace& pace, bool marked, bool travels = false) {
    an::ClipSource src;
    src.name = name;
    src.duration = pace.seconds;
    src.sample_rate = 60;
    src.settings.loop = true;
    const int frames = static_cast<int>(std::lround(pace.seconds * 60));
    std::vector<an::Pose> poses;
    an::PoseSpace space;
    space.skeleton = &r.bones;
    an::Pose rest;
    r.bones.to_model(r.bones.rest, rest);
    float reach = 1;
    for (const Leg& l : r.legs) reach = std::min(reach, rest[static_cast<std::size_t>(l.thigh)].t.y - rest[static_cast<std::size_t>(l.foot)].t.y);
    const float half = 0.5f * pace.stride * pace.stays, low = reach - std::sqrt(0.97f * reach * reach - half * half);
    for (int k = 0; k <= frames; ++k) {
        space.local = r.bones.rest;
        space.local[static_cast<std::size_t>(r.hips)].t.y -= low;
        space.build();
        for (const Leg& l : r.legs) {
            const float at = part_of(static_cast<float>(k % frames) / static_cast<float>(frames) - l.down);
            an::Bone to = rest[static_cast<std::size_t>(l.foot)];
            if (at < pace.stays) to.t.z += pace.stride * (0.5f * pace.stays - at);
            else {
                const float air = (at - pace.stays) / (1 - pace.stays), s = std::sin(3.14159265f * air);
                to.t.z += half * (2 * air * air * (3 - 2 * air) - 1);
                to.t.y += pace.lift * s * s;
            }
            an::two_bone_ik(space, l.foot, to.t, &to.r, {0, 0, 1}, 1);
        }
        poses.push_back(space.local);
        if (k > 0) for (std::size_t b = 0; b < poses.back().size(); ++b) {
            an::Quat& q = poses.back()[b].r;
            const an::Quat& p = poses[poses.size() - 2][b].r;
            if (q.x * p.x + q.y * p.y + q.z * p.z + q.w * p.w < 0) q = {-q.x, -q.y, -q.z, -q.w};
        }
    }
    const auto curve = [&](auto value) {
        std::vector<an::CurveKey> keys;
        for (int k = 0; k <= frames; ++k) {
            const float slope = (value(poses[static_cast<std::size_t>((k + 1) % frames)]) - value(poses[static_cast<std::size_t>((k + frames - 1) % frames)])) * 30;
            keys.push_back({static_cast<float>(k) / 60, value(poses[static_cast<std::size_t>(k)]), slope, slope, false});
        }
        return keys;
    };
    for (std::size_t b = 1; b < r.bones.size(); ++b) {
        an::BoneCurves c;
        c.bone = r.bones.names[b];
        c.has_r = true;
        c.r[0].keys = curve([b](const an::Pose& p) { return p[b].r.x; });
        c.r[1].keys = curve([b](const an::Pose& p) { return p[b].r.y; });
        c.r[2].keys = curve([b](const an::Pose& p) { return p[b].r.z; });
        c.r[3].keys = curve([b](const an::Pose& p) { return p[b].r.w; });
        if (static_cast<int>(b) == r.hips) {
            c.has_t = true;
            c.t[0].keys = curve([b](const an::Pose& p) { return p[b].t.x; });
            c.t[1].keys = curve([b](const an::Pose& p) { return p[b].t.y; });
            c.t[2].keys = curve([b](const an::Pose& p) { return p[b].t.z; });
        }
        src.bones.push_back(c);
    }
    if (travels) {
        src.root_bone = r.bones.names[0];
        an::BoneCurves root;
        root.bone = src.root_bone;
        root.has_t = true;
        for (int k = 0; k <= frames; ++k) for (std::size_t c = 0; c < 3; ++c) root.t[c].keys.push_back({static_cast<float>(k) / 60, c == 2 ? pace.speed() * static_cast<float>(k) / 60 : 0.0f, c == 2 ? pace.speed() : 0.0f, c == 2 ? pace.speed() : 0.0f, false});
        src.bones.push_back(root);
    }
    if (marked) for (std::size_t l = 0; l < 2; ++l) {
        const char* side = l == 0 ? "L" : "R";
        src.markers.push_back({r.legs[l].down * pace.seconds, std::string("plant.") + side});
        src.markers.push_back({part_of(r.legs[l].down + pace.stays) * pace.seconds, std::string("lift.") + side});
    }
    std::ranges::sort(src.markers, {}, &an::ClipMarker::time);
    return an::compress(src, {}, &r.bones);
}

js::Value parsed(const std::string& text) {
    js::Value v;
    js::ParseError error;
    JAGE_CHECK(js::parse(text, v, error));
    return v;
}
void wound(const std::string& parts) {
    an::MoveModifier m;
    std::vector<std::string> issues;
    JAGE_CHECK(an::modifier_from_json(parsed(R"({"format":"jage-move-modifier","name":"wound","in":0.3,"out":0.3,"parts":[)" + parts + "]}"), m, issues));
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(issues.empty());
    an::register_modifier(kWound, m);
}
std::string limp(const std::string& leg, const std::string& more = "") {
    return R"({"kind":"gait","leg":")" + leg + R"(","ground_time":[1,0.65],"step":[1,0.5],"lift":[1,0.3],"stiff":[0,0.6],"turned_out":[0,12],"sink":[0,0.04],"hips_drop":[0,6],"trunk_over":[0,8])" + more + "}";
}

float g_rise = 0;       // the ground's slope along z
bool g_stairs = false;  // in steps of 30 cm
float ground_at(float z) { return g_stairs ? std::floor(z / 0.3f) * 0.3f * g_rise : z * g_rise; }

// A figure a controller moves evenly along z while its clip steps in place.
struct Walker {
    Rig rig;
    Pace pace;
    ecs::World world;
    ecs::Entity e;
    float z = 0, drawn_z = 0, slow = 1;  // `slow`: of the pace of its clip
    [[nodiscard]] float speed() const { return slow * pace.speed(); }
    Walker(Rig r, const Pace& p, bool marked = true, bool places_feet = false) : rig(std::move(r)), pace(p) {
        an::reset_system();
        an::link_animation_components();
        an::Avatar avatar;
        avatar.name = "figure";
        avatar.skeleton = rig.bones;
        an::register_avatar(kAvatar, avatar);
        an::register_clip(kStep, stepping(rig, "step", pace, marked));
        an::Graph g;
        std::vector<std::string> issues;
        JAGE_CHECK(an::graph_from_json(parsed(R"({"format":"jage-anim-graph","name":"g","motions":[{"name":"step","clip":"0000000000000093"}],"layers":[{"name":"Base","machine":{"name":"Base","default":"Step","states":[{"name":"Step","motion":0}]}}]})"), g, issues));
        an::register_graph(kGraph, g);
        e = world.create<sc::Transform, an::Animator, an::CapsuleMotion>();
        world.get<an::Animator>(e)->graph.id = kGraph;
        world.get<an::Animator>(e)->avatar.id = kAvatar;
        world.get<an::CapsuleMotion>(e)->velocity = {0, 0, pace.speed()};
        if (!places_feet) return;
        (void)world.set(e, an::FootPlacement{.foot_height = 0});
        an::set_ground_probe([](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
            const float y = ground_at(from.z);
            if (from.y < y || to.y > y) return false;
            hit = {from.x, y, from.z};
            normal = an::normalize(g_stairs ? an::Vec3{0, 1, 0} : an::Vec3{0, 1, -g_rise});
            return true;
        });
    }
    ~Walker() { an::set_ground_probe({}); }
    void stand_at(float to) {
        world.get<sc::Transform>(e)->position = {0, g_rise * to, to};
        world.get<sc::LocalToWorld>(e)->value = sc::Mat4::translation(0, g_rise * to, to);
    }
    void show(float alpha) {
        drawn_z = z - speed() * static_cast<float>(kTick) * (1 - alpha);
        stand_at(drawn_z);
        an::present_world(world, alpha, static_cast<float>(kTick) * 0.5f);
        stand_at(z);
    }
    template <class Seen> void go(int ticks, Seen seen) {
        for (int i = 0; i < ticks; ++i) {
            world.get<an::CapsuleMotion>(e)->velocity = {0, 0, speed()};
            z += speed() * static_cast<float>(kTick);
            stand_at(z);
            an::tick_world(world, kTick);
            an::tick_modifiers(world, kTick);
            for (const float alpha : {0.5f, 1.0f}) { show(alpha); seen(alpha); }
        }
    }
    void go(int ticks) { go(ticks, [](float) {}); }
    // The place in the clip's cycle that is drawn.
    [[nodiscard]] float place(float alpha) const {
        const an::AnimatorLayerState& l = world.get_read<an::AnimatorState>(e)->layers[0];
        return part_of(static_cast<float>(jage::core::normalized(l.previous_time) + jage::core::loop_difference(l.time, l.previous_time) * static_cast<double>(alpha)));
    }
    [[nodiscard]] an::Pose pose() const {
        an::Pose model;
        rig.bones.to_model(an::last_pose(world, e), model);
        return model;
    }
    [[nodiscard]] const an::MoveModifiers& moves() const { return *world.get_read<an::MoveModifiers>(e); }
};

struct Seen {
    float slide = 0;                      // metres a standing foot went over the ground
    std::array<float, 4> stands{};        // of the time, per leg
    float drop = 0;                       // degrees the hips were tipped to the other side while the first leg carried the most
    float low = 0;                        // metres the hips were lower then than while the second one did
    float lead = 0;                       // metres the hips went ahead of the figure at most, either way
    float jump = 0;                       // metres they moved in a frame at most, beside the figure's own way
    float over = 0;                       // degrees the trunk leans over the first leg while that carries the most
    std::array<float, 2> steps{};         // metres a foot came down ahead of the other one
    std::array<float, 2> rises{};         // metres a foot went up at most
};
Seen watch(Walker& w, int cycles) {
    Seen out;
    std::array<bool, 4> stood{}, stood_once{};
    std::array<an::Vec3, 4> at{};
    std::array<float, 2> sum{}, height{}, count{};
    float frames = 0, level = 0, lean = 0;
    an::Vec3 last{};
    w.go(static_cast<int>(std::lround(static_cast<float>(cycles) * w.pace.seconds * 60)), [&](float alpha) {
        const an::Pose pose = w.pose();
        const float place = w.place(alpha);
        frames += 1;
        for (std::size_t l = 0; l < w.rig.legs.size(); ++l) {
            const float gone = part_of(place - w.rig.legs[l].down);
            out.stands[l] += gone < w.pace.stays ? 1 : 0;
            const bool stands = gone > 0.03f && gone < w.pace.stays - 0.03f;
            an::Vec3 foot = pose[static_cast<std::size_t>(w.rig.legs[l].foot)].t;
            foot.z += w.drawn_z;
            if (stands && stood[l]) out.slide = std::max(out.slide, std::hypot(foot.x - at[l].x, foot.z - at[l].z));
            if (stands && !stood[l]) {
                at[l] = foot;
                if (l < 2 && stood_once[1 - l]) out.steps[l] = foot.z - at[1 - l].z;
                stood_once[l] = true;
            }
            if (l < 2 && stood_once[l]) out.rises[l] = std::max(out.rises[l], foot.y - at[l].y);
            stood[l] = stands;
            if (l < 2 && std::abs(gone - 0.5f * w.pace.stays) < 0.06f) {
                const an::Vec3 a = pose[static_cast<std::size_t>(w.rig.legs[0].thigh)].t, b = pose[static_cast<std::size_t>(w.rig.legs[1].thigh)].t;
                sum[l] += std::atan2(a.y - b.y, std::abs(a.x - b.x)) * 57.29578f;
                height[l] += pose[static_cast<std::size_t>(w.rig.hips)].t.y;
                count[l] += 1;
                const an::Vec3 trunk = an::sub(pose[static_cast<std::size_t>(w.rig.hips) + 2].t, pose[static_cast<std::size_t>(w.rig.hips) + 1].t);
                if (l == 0) lean += std::atan2(trunk.x, trunk.y) * 57.29578f;
            }
        }
        out.lead = std::max(out.lead, std::abs(pose[static_cast<std::size_t>(w.rig.hips)].t.z - level));
        const an::Vec3 hips = pose[static_cast<std::size_t>(w.rig.hips)].t;
        if (frames > 1) out.jump = std::max(out.jump, an::length(an::sub(hips, last)));
        last = hips;
    });
    for (float& s : out.stands) s /= frames;
    out.drop = sum[0] / std::max(1.0f, count[0]);
    out.over = lean / std::max(1.0f, count[0]);
    out.low = height[1] / std::max(1.0f, count[1]) - height[0] / std::max(1.0f, count[0]);
    return out;
}
}  // namespace

// A figure moved in any direction, and what its feet and its body do over the ground.
struct Course {
    Walker& w;
    an::Vec3 at{}, before{};
    float yaw = 0, yaw_before = 0;
    std::vector<int> feet{};
    float slide = 0, foot_jump = 0, body_jump = 0;  // metres: a foot over the ground while its clip has it stand, a foot and the hips in one frame beside the figure's own way
    std::array<std::optional<an::Vec3>, 2> stood{}, last_foot{};
    std::optional<an::Vec3> last_hips{};
    bool measures = true, between = true;           // `between`: also halfway through a tick
    std::function<float(float)> place{};            // of what moves the legs, where that is not the graph's base layer
    int rate = 0, passed = 0, shown = 0;            // frames a second, each where it falls between the ticks; 0: two a tick

    void put(an::Vec3 p, float turned) {
        const an::Quat q = an::qaxis_angle({0, 1, 0}, turned);
        w.world.get<sc::Transform>(w.e)->position = p;
        w.world.get<sc::Transform>(w.e)->rotation = q;
        w.world.get<sc::LocalToWorld>(w.e)->value = sc::Mat4::translation(p.x, p.y, p.z) * sc::Mat4::rotation(q);
    }
    void look(float alpha) {
        an::Vec3 p = an::add(before, an::mul(an::sub(at, before), alpha));
        const float turned = yaw_before + (yaw - yaw_before) * alpha;
        put(p, turned);
        an::present_world(w.world, alpha, static_cast<float>(rate > 0 ? 1.0 / rate : kTick * 0.5));
        const an::Pose pose = w.pose();
        const auto seen = [&](int bone) { return an::qrotate(an::qaxis_angle({0, 1, 0}, turned), pose[static_cast<std::size_t>(bone)].t); };
        const an::Vec3 hips = seen(w.rig.hips);
        if (measures && last_hips) body_jump = std::max(body_jump, std::hypot(hips.x - last_hips->x, hips.z - last_hips->z));
        last_hips = hips;
        for (std::size_t l = 0; l < 2; ++l) {
            const an::Vec3 foot = seen(w.rig.legs[l].foot), over = an::add(p, foot);
            if (measures && last_foot[l]) foot_jump = std::max(foot_jump, std::hypot(foot.x - last_foot[l]->x, foot.z - last_foot[l]->z));
            last_foot[l] = foot;
            const float gone = part_of((place ? place(alpha) : w.place(alpha)) - w.rig.legs[l].down);
            if (!(gone > 0.03f && gone < w.pace.stays - 0.03f)) { stood[l].reset(); continue; }
            if (!stood[l]) stood[l] = over;
            if (measures) slide = std::max(slide, std::hypot(over.x - stood[l]->x, over.z - stood[l]->z));
        }
        put(at, yaw);
    }
    // `turning`: radians a second, the way it goes with it
    void go(int ticks, an::Vec3 velocity, float turning = 0) {
        for (int i = 0; i < ticks; ++i) {
            before = at, yaw_before = yaw;
            yaw += turning * static_cast<float>(kTick);
            const an::Vec3 way = an::qrotate(an::qaxis_angle({0, 1, 0}, yaw), velocity);
            at = an::add(at, an::mul(way, static_cast<float>(kTick)));
            put(at, yaw);
            an::tick_world(w.world, kTick);
            an::tick_modifiers(w.world, kTick);
            if (auto* motion = w.world.get<an::CapsuleMotion>(w.e)) motion->velocity = way;  // the motor runs after them
            ++passed;
            if (rate > 0) {
                for (; shown * 60 <= passed * rate; ++shown) look(std::clamp(static_cast<float>(shown * 60 - (passed - 1) * rate) / static_cast<float>(rate), 0.0f, 1.0f));
                continue;
            }
            if (between) look(0.5f);
            look(1);
        }
    }
};

JAGE_TEST(gait, the_clock_gives_a_leg_the_time_on_the_ground_that_is_asked) {
    an::StepCycle c;
    c.seconds = 1;
    c.count = 2;
    c.feet[0] = {0.1f, 0.62f};
    c.feet[1] = {0.6f, 0.62f};
    for (const float share : {0.85f, 0.7f, 0.6f}) {
        std::array<an::LegGait, 2> legs{};
        legs[1].ground_time = share;
        const an::GaitClock clock = an::gait_clock(legs, c, 0);
        const double stands = an::even_at(clock, static_cast<double>(0.6f + 0.62f)) - an::even_at(clock, static_cast<double>(0.6f));
        std::printf("    asked %.2f of %.2f: %.3f, swing %.2f\n", static_cast<double>(share), 0.62, stands / 0.62, clock.swing);
        JAGE_CHECK(std::abs(stands / 0.62 - static_cast<double>(share)) < 0.04);
        double before = an::even_at(clock, -0.01);
        for (int i = 0; i <= 200; ++i) {
            const double at = i * 0.01, even = an::even_at(clock, at);
            JAGE_CHECK(even > before && std::abs(an::place_at(clock, even) - at) < 1e-7);
            before = even;
        }
        JAGE_CHECK(std::abs(an::even_at(clock, 1.3) - an::even_at(clock, 0.3) - 1) < 1e-7);
    }
    // two alike wounds on both sides leave the clock even
    std::array<an::LegGait, 2> both{};
    both[0].ground_time = both[1].ground_time = 0.7f;
    JAGE_CHECK(an::gait_clock(both, c, 0).swing < 1e-6);
}

JAGE_TEST(gait, foot_falls_are_found_in_a_clip_without_markers) {
    for (const Pace& pace : {kWalk, kRun}) for (const Rig& rig : {person(), stocky(), creature()}) {
        const an::Clip clip = stepping(rig, "step", pace, false);
        std::vector<int> feet;
        for (const Leg& l : rig.legs) feet.push_back(l.foot);
        const an::ClipSteps steps = an::find_steps(clip, an::bind_clip(clip, rig.bones), rig.bones, feet);
        float worst = 0;
        for (std::size_t l = 0; l < rig.legs.size(); ++l) {
            JAGE_CHECK(steps.feet[l].size() == 1);
            if (steps.feet[l].size() != 1) continue;
            const an::FootStand s = steps.feet[l][0];
            worst = std::max(worst, std::abs(part_of(s.from / pace.seconds - rig.legs[l].down + 0.5f) - 0.5f));
            worst = std::max(worst, std::abs((s.to - s.from) / pace.seconds - pace.stays));
        }
        std::printf("    %zu legs, %.0f %% on the ground: %.3f of a cycle off at most\n", rig.legs.size(), static_cast<double>(pace.stays * 100), static_cast<double>(worst));
        JAGE_CHECK(worst < 0.07f);
    }
}

JAGE_TEST(gait, at_strength_0_the_pose_is_the_clips_to_the_bit) {
    std::vector<an::Pose> poses[2];
    for (int with = 0; with < 2; ++with) {
        Walker w(person(), kWalk);
        wound(limp("left") + "," + limp("right"));
        if (with == 1) JAGE_CHECK(an::put_modifier(w.world, w.e, kWound, {.strength = 0}));
        w.go(150, [&](float) { poses[with].push_back(w.pose()); });
        if (with == 1) JAGE_CHECK(w.moves().step_rate == 1);
    }
    std::size_t other = 0;
    for (std::size_t i = 0; i < poses[0].size(); ++i) other += std::memcmp(poses[0][i].data(), poses[1][i].data(), poses[0][i].size() * sizeof(an::Bone)) != 0 ? 1 : 0;
    JAGE_CHECK(poses[0].size() == 300 && poses[1].size() == 300 && other == 0);
}

JAGE_TEST(gait, a_wounded_leg_steps_as_the_asset_says_and_no_standing_foot_slides) {
    for (const bool marked : {true, false}) for (const Pace& pace : {kWalk, kRun}) {
        Walker even(person(), pace, marked);
        even.go(60);
        const Seen own = watch(even, 4);
        for (const float strength : {0.3f, 0.6f, 1.0f}) {
            Walker w(person(), pace, marked);
            wound(limp("left"));
            JAGE_CHECK(an::put_modifier(w.world, w.e, kWound, {.strength = strength}));
            w.go(180);
            const Seen s = watch(w, 6);
            std::printf("    %s, %s, strength %.1f: slides %.1f mm (even %.1f), left stands %.2f of its time, right %.2f, hips tip %.1f degrees and go %.0f mm down, body %.0f mm ahead at most\n", &pace == &kWalk || pace.stays > 0.5f ? "walk" : "run",
                        marked ? "marked" : "found", static_cast<double>(strength), static_cast<double>(s.slide * 1000), static_cast<double>(own.slide * 1000), static_cast<double>(s.stands[0] / pace.stays),
                        static_cast<double>(s.stands[1] / pace.stays), static_cast<double>(s.drop), static_cast<double>(s.low * 1000), static_cast<double>(s.lead * 1000));
            JAGE_CHECK(s.slide < own.slide + 0.005f);
            // long strides are held back by how far the body may go ahead of the character
            const float over = s.stands[0] / pace.stays - (1 - 0.35f * strength);
            JAGE_CHECK(over > -0.06f && over < (pace.stays > 0.5f ? 0.06f : 0.1f) && s.stands[1] >= pace.stays * 0.98f);
            JAGE_CHECK(s.drop > 4.5f * strength && s.drop < 6.5f * strength);
            JAGE_CHECK(s.low > 0.02f * strength);
            std::printf("      steps %.0f and %.0f mm (even %.0f), feet %.0f and %.0f mm up (even %.0f), trunk %.1f degrees over the leg\n", static_cast<double>(s.steps[0] * 1000), static_cast<double>(s.steps[1] * 1000), static_cast<double>(own.steps[0] * 1000),
                        static_cast<double>(s.rises[0] * 1000), static_cast<double>(s.rises[1] * 1000), static_cast<double>(own.rises[0] * 1000), static_cast<double>(s.over - own.over));
            const float half = 0.5f * pace.stride, step = 1 - 0.5f * strength;
            JAGE_CHECK(std::abs(s.steps[0] - step * half) < 0.1f * half && std::abs(s.steps[1] - (2 - step) * half) < 0.1f * half);
            JAGE_CHECK(std::abs(s.rises[0] / own.rises[0] - (1 - 0.7f * strength)) < 0.15f && s.over - own.over > 5 * strength && s.over - own.over < 10 * strength);
        }
    }
}

// The wound slows the figure while its walk in place goes on as fast as before: a foot leaves the ground where it stood and goes ahead from there.
JAGE_TEST(gait, a_foot_of_a_slowed_figure_does_not_go_back_as_it_leaves_the_ground) {
    for (const bool held : {true, false}) for (const Rig& rig : {person(), stocky()}) for (const char* leg : {"left", "right"}) {
        float even = 0;  // metres a foot goes back over the ground at most without a wound
        for (const float strength : {0.0f, 0.5f, 1.0f}) {
            Walker w(rig, kWalk);
            w.slow = 1 - 0.38f * strength;
            (void)w.world.set(w.e, an::StrideWarp{});
            if (held) (void)w.world.set(w.e, an::FootLock{.source = an::FootContactSource::Markers});
            wound(limp(leg));
            JAGE_CHECK(an::put_modifier(w.world, w.e, kWound, {.strength = strength}));
            w.go(180);
            float back = 0;
            std::array<float, 2> farthest{-1e9f, -1e9f};
            w.go(240, [&](float) {
                const an::Pose pose = w.pose();
                for (std::size_t l = 0; l < 2; ++l) {
                    const float at = pose[static_cast<std::size_t>(rig.legs[l].foot)].t.z + w.drawn_z;
                    farthest[l] = std::max(farthest[l], at);
                    back = std::max(back, farthest[l] - at);
                }
            });
            if (strength == 0) even = back;
            std::printf("    %s, %s leg of %s, %.2f of its walk's pace: a foot goes %.1f mm back over the ground at most\n", held ? "held" : "free", leg, rig.bones.rest[1].t.y > 0.7f ? "a person" : "a stocky one",
                        static_cast<double>(w.slow), static_cast<double>(back * 1000));
            JAGE_CHECK(back < even + 0.01f);
        }
    }
}

JAGE_TEST(gait, on_a_slope_and_on_stairs_the_feet_stand_as_well) {
    for (const bool stairs : {false, true}) {
        g_rise = stairs ? 0.5f : 0.25f;
        g_stairs = stairs;
        Walker even(person(), kWalk, true, true);
        even.go(60);
        const Seen own = watch(even, 4);
        Walker w(person(), kWalk, true, true);
        wound(limp("left"));
        JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
        w.go(180);
        const Seen s = watch(w, 6);
        std::printf("    %s: slides %.1f mm (even %.1f), left stands %.2f of its time\n", stairs ? "stairs" : "slope", static_cast<double>(s.slide * 1000), static_cast<double>(own.slide * 1000), static_cast<double>(s.stands[0] / kWalk.stays));
        JAGE_CHECK(s.slide < own.slide + 0.01f && s.stands[0] < 0.75f * kWalk.stays);
    }
    g_rise = 0;
    g_stairs = false;
}

JAGE_TEST(gait, other_proportions_and_four_legs_limp_too) {
    for (int kind = 0; kind < 2; ++kind) {
        const Rig rig = kind == 0 ? stocky() : creature();
        const Pace pace{0.9f, kind == 0 ? 0.8f : 0.6f, 0.62f, 0.08f};
        Walker w(rig, pace, false);
        if (kind == 1) {
            an::FootPlacement paws{.enabled = false};
            for (const Leg& l : rig.legs) paws.legs.push_back({schema::intern(rig.bones.names[static_cast<std::size_t>(l.foot)]), {}});
            (void)w.world.set(w.e, paws);
        }
        wound(limp(kind == 0 ? "left" : "HindLeftPaw"));
        JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
        w.go(180);
        const Seen s = watch(w, 6);
        std::printf("    %zu legs: slides %.1f mm, stands %.2f %.2f %.2f %.2f of the time, hips tip %.1f degrees\n", rig.legs.size(), static_cast<double>(s.slide * 1000), static_cast<double>(s.stands[0]), static_cast<double>(s.stands[1]),
                    static_cast<double>(s.stands[2]), static_cast<double>(s.stands[3]), static_cast<double>(s.drop));
        JAGE_CHECK(s.slide < 0.008f && s.stands[0] < 0.75f * pace.stays && s.drop > 4);
        for (std::size_t l = 1; l < rig.legs.size(); ++l) JAGE_CHECK(s.stands[l] > s.stands[0]);
    }
}

// The clip's own pose at that place of it, without the way its root goes.
an::Pose pose_of(const Rig& rig, const an::Clip& clip, float place) {
    an::Pose local = rig.bones.rest, model;
    an::sample(clip, an::bind_clip(clip, rig.bones), place * clip.duration, local);
    local[0] = rig.bones.rest[0];
    rig.bones.to_model(local, model);
    return model;
}
float apart(const an::Pose& a, const an::Pose& b) {
    float most = 0;
    for (std::size_t i = 0; i < a.size(); ++i) most = std::max(most, an::length(an::sub(a[i].t, b[i].t)));
    return most;
}

// A take of its own stands in: the pose is the take's, and nothing of the computed gait lies on it.
JAGE_TEST(gait, where_a_recorded_limp_plays_the_computed_one_rests) {
    Walker w(person(), kWalk);
    const an::Clip take = stepping(w.rig, "limp", {1.1f, 0.9f, 0.5f, 0.05f}, true);
    an::register_clip(kLimpTake, take);
    wound(R"({"kind":"takes","replace":[{"clip":"0000000000000093","with":"0000000000000094"}]},)" + limp("left", R"(,"only_without_takes":true)"));
    JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
    w.go(180);
    float most = 0;
    w.go(120, [&](float alpha) { most = std::max(most, apart(w.pose(), pose_of(w.rig, take, w.place(alpha)))); });
    std::printf("    %.2f mm apart at most\n", static_cast<double>(most * 1000));
    JAGE_CHECK(most < 0.0005f && w.moves().step_rate == 1);
}

JAGE_TEST(gait, coming_in_and_going_out_the_feet_stand_and_the_body_does_not_jump) {
    Walker w(person(), kWalk);
    wound(limp("left"));
    w.go(60);
    const Seen before = watch(w, 2);
    JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
    const Seen in = watch(w, 2), on = watch(w, 2);
    JAGE_CHECK(an::take_modifier(w.world, w.e, kWound));
    const Seen out = watch(w, 2);
    std::printf("    a standing foot slides %.1f and %.1f mm, %.1f without; the hips move %.1f and %.1f mm a frame at most, %.1f while it limps\n", static_cast<double>(in.slide * 1000), static_cast<double>(out.slide * 1000), static_cast<double>(before.slide * 1000),
                static_cast<double>(in.jump * 1000), static_cast<double>(out.jump * 1000), static_cast<double>(on.jump * 1000));
    JAGE_CHECK(in.slide < 0.003f && out.slide < 0.003f && in.jump < 1.6f * on.jump && out.jump < 1.6f * on.jump && w.moves().active.empty());
    float off = 0;
    w.go(60, [&](float) { off = std::max(off, std::abs(w.pose()[1].t.z)); });
    JAGE_CHECK(off < 1e-4f && w.moves().lead == 0 && w.moves().step_rate == 1);
}

// Bug: the feet's places and the body's lead turned with the velocity of the very frame, so a standing foot jumped as the figure turned back.
JAGE_TEST(gait, a_foot_that_stands_stays_as_the_figure_turns_back_or_round_a_corner) {
    for (const bool back : {true, false}) {
        float slides[2]{}, jumps[2]{};
        for (int wounded = 0; wounded < 2; ++wounded) {
            Walker w(person(), kWalk);
            wound(limp("left"));
            if (wounded == 1) JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
            Course c{.w = w, .between = !back};
            const an::Vec3 ahead{0, 0, kWalk.speed()};
            c.measures = false;
            c.go(180, ahead);
            c.measures = true;
            if (back) for (int turn = 1; turn <= 4; ++turn) {
                w.world.get<an::Animator>(w.e)->speed = turn % 2 == 1 ? -1.0f : 1.0f;  // the walk played backwards: its feet stand as before
                c.go(47, an::mul(ahead, turn % 2 == 1 ? -1.0f : 1.0f));
            } else c.go(240, ahead, 1.5f);
            slides[wounded] = c.slide, jumps[wounded] = c.body_jump;
        }
        std::printf("    %s: a standing foot slides %.1f mm (%.1f unhurt), the hips move %.1f mm a frame (%.1f)\n", back ? "back and forth" : "round a corner", static_cast<double>(slides[1] * 1000),
                    static_cast<double>(slides[0] * 1000), static_cast<double>(jumps[1] * 1000), static_cast<double>(jumps[0] * 1000));
        JAGE_CHECK((back ? slides[1] < 0.005f : slides[1] < 1.4f * slides[0]) && jumps[1] < 0.015f);
    }
}

// Bug: a walk played backwards never limped.
JAGE_TEST(gait, a_walk_played_backwards_limps_as_well) {
    Walker w(person(), kWalk);
    wound(limp("left"));
    JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
    w.world.get<an::Animator>(w.e)->speed = -1;
    Course c{.w = w, .measures = false, .between = false};
    c.go(180, {0, 0, -kWalk.speed()});
    c.measures = true;
    float tip = 0, stands = 0;
    for (int i = 0; i < 120; ++i) {
        c.go(1, {0, 0, -kWalk.speed()});
        const an::Pose pose = w.pose();
        tip = std::max(tip, std::atan2(pose[4].t.y - pose[7].t.y, 0.2f) * 57.29578f);
        stands += part_of(w.place(1)) < kWalk.stays ? 1.0f / 120 : 0.0f;
    }
    std::printf("    the hips tip %.1f degrees, the bad leg stands %.2f of its time, a standing foot slides %.1f mm\n", static_cast<double>(tip), static_cast<double>(stands / kWalk.stays), static_cast<double>(c.slide * 1000));
    JAGE_CHECK(tip > 4.5f && stands < 0.75f * kWalk.stays && c.slide < 0.005f);
}

// Bug: at Animator.speed 0 the limp vanished in one frame and came back in one.
JAGE_TEST(gait, a_figure_whose_clock_stands_keeps_its_limp) {
    Walker w(person(), kWalk);
    wound(limp("left"));
    JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
    Course c{.w = w, .measures = false};
    float apart = 0;
    c.measures = false;
    for (int stop = 0; stop < 4; ++stop) {
        c.go(stop == 0 ? 200 : 41, {0, 0, kWalk.speed()});
        c.measures = true;
        const an::Pose before = w.pose();
        w.world.get<an::Animator>(w.e)->speed = 0;
        c.go(30, {});
        const an::Pose after = w.pose();
        for (std::size_t b = 0; b < after.size(); ++b) apart = std::max(apart, an::length(an::sub(after[b].t, before[b].t)));
        w.world.get<an::Animator>(w.e)->speed = 1;
    }
    std::printf("    while it stands a bone moves %.2f mm; before and after a standing foot slides %.1f mm and the hips move %.1f mm a frame\n", static_cast<double>(apart * 1000), static_cast<double>(c.slide * 1000),
                static_cast<double>(c.body_jump * 1000));
    JAGE_CHECK(apart < 0.001f && c.slide < 0.005f && c.body_jump < 0.012f);
}

// Bugs: without CapsuleMotion the clock was bent and nothing made up for it, and `step` did nothing; on a figure its clips move neither.
// One the game moves by the root motion it is handed got the lead twice.
JAGE_TEST(gait, a_figure_without_a_known_velocity_and_one_its_clips_move_limp_alike) {
    for (const int moved : {0, 1, 2}) {
        const bool by_clip = moved > 0;
        Walker w(person(), kWalk);
        wound(limp("left"));
        (void)w.world.remove(w.e, ecs::type_id<an::CapsuleMotion>());
        JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
        Course c{.w = w, .measures = false};
        if (by_clip) an::register_clip(kStep, stepping(w.rig, "step", kWalk, true, true));
        w.world.get<an::Animator>(w.e)->apply_root_motion = by_clip;
        if (moved == 2) w.world.get<an::Animator>(w.e)->root_motion_mode = an::RootMotionMode::Expose;
        std::array<std::optional<float>, 2> down{};
        std::array<float, 2> steps{};
        for (int i = 0; i < 480; ++i) {
            c.measures = i > 180;
            if (by_clip) {  // the tick moves it
                c.before = c.at;
                an::tick_world(w.world, kTick);
                if (moved == 2) c.at = an::add(c.at, w.world.get_read<an::RootMotion>(w.e)->delta_position);
                else c.at = w.world.get_read<sc::Transform>(w.e)->position;
                c.put(c.at, 0);
                an::tick_modifiers(w.world, kTick);
                for (const float alpha : {0.5f, 1.0f}) c.look(alpha);
            } else c.go(1, {0, 0, kWalk.speed()});
            for (std::size_t l = 0; l < 2; ++l) if (c.stood[l] && down[l] != c.stood[l]->z) {
                down[l] = c.stood[l]->z;
                if (down[1 - l]) steps[l] = *down[l] - *down[1 - l];
            }
        }
        std::printf("    %s: a standing foot slides %.1f mm, the bad leg steps %.0f mm and the good one %.0f\n", moved == 0 ? "moved by the game" : moved == 1 ? "moved by its clips" : "moved by the game with the clips' own way", static_cast<double>(c.slide * 1000),
                    static_cast<double>(steps[0] * 1000), static_cast<double>(steps[1] * 1000));
        JAGE_CHECK(c.slide < 0.006f && steps[0] < 0.65f * steps[1] && steps[0] > 0.2f && c.at.z > 7);
    }
}

// Bug: an idle loop marked where its feet stand, with no lift, as an import finds them, counted as a walk of one step a loop.
JAGE_TEST(gait, in_an_idle_loop_with_marked_feet_nothing_limps) {
    Walker w(person(), kWalk);
    wound(limp("left"));
    an::Clip idle = stepping(w.rig, "idle", {2, 0, 0.62f, 0}, false);
    idle.markers = {{0, "plant.L"}, {0, "plant.R"}};
    an::register_clip(kStep, idle);
    Course c{.w = w};
    c.go(30, {});
    const an::Pose before = w.pose();
    JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
    float most = 0, bent = 0;
    for (int i = 0; i < 240; ++i) {
        c.go(1, {});
        bent = std::max(bent, std::abs(w.moves().step_rate - 1));
        const an::Pose pose = w.pose();
        for (const int b : {w.rig.hips, w.rig.legs[0].foot, w.rig.legs[1].foot}) most = std::max(most, an::length(an::sub(pose[static_cast<std::size_t>(b)].t, before[static_cast<std::size_t>(b)].t)));
    }
    std::printf("    hips and feet go %.1f mm from their place, the clock is bent by %.2f\n", static_cast<double>(most * 1000), static_cast<double>(bent));
    JAGE_CHECK(most < 0.001f && bent == 0);
}

// Bug: a layer on the legs with a clock of its own slid by what the clock of the clip below it was bent.
JAGE_TEST(gait, under_a_layer_with_its_own_clock_on_the_legs_the_gait_rests) {
    std::array<float, 2> slide{}, tip{};
    for (std::size_t wounded = 0; wounded < 2; ++wounded) {
        Walker w(person(), kWalk);
        an::register_clip(kWalkLayer, stepping(w.rig, "carry", kWalk, true));
        wound(R"({"kind":"layer","clip":"0000000000000097","mode":"replace"})" + (wounded == 1 ? "," + limp("left") : std::string()));
        Course c{.w = w, .measures = false};
        c.go(20, {0, 0, kWalk.speed()});
        JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
        c.place = [&](float alpha) {
            const an::AnimatorLayerState& l = w.moves().layers[0].state;
            return part_of(static_cast<float>(jage::core::normalized(l.previous_time) + jage::core::loop_difference(l.time, l.previous_time) * static_cast<double>(alpha)));
        };
        c.go(24, {0, 0, kWalk.speed()});
        c.measures = true, c.stood = {};  // the layer is in: a stand counts from here
        for (int i = 0; i < 240; ++i) {
            c.go(1, {0, 0, kWalk.speed()});
            const an::Pose pose = w.pose();
            tip[wounded] = std::max(tip[wounded], std::abs(std::atan2(pose[4].t.y - pose[7].t.y, 0.2f)) * 57.29578f);
        }
        slide[wounded] = c.slide;
    }
    std::printf("    a standing foot slides %.1f mm, %.1f unhurt; the hips tip %.1f degrees\n", static_cast<double>(slide[1] * 1000), static_cast<double>(slide[0] * 1000), static_cast<double>(tip[1]));
    JAGE_CHECK(slide[0] < 0.005f && slide[1] < slide[0] + 0.001f && tip[1] < 0.1f);
}

// Bug: as the figure stopped, a layer in step lost its place in the steps, and the rest of the limp went in that frame.
JAGE_TEST(gait, as_a_figure_with_a_layer_in_step_on_its_legs_stops_the_limp_goes_out_smoothly) {
    float walks = 0, stops = 0;
    for (const int until : {190, 197, 204, 211, 218}) {
        Walker w(person(), kWalk, false);
        an::register_clip(kWalkLayer, stepping(w.rig, "carry", kWalk, true));
        wound(R"({"kind":"layer","clip":"0000000000000097","mode":"replace","in_step":true},)" + limp("left"));
        Course c{.w = w, .measures = false};
        JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
        c.go(120, {0, 0, kWalk.speed()});
        c.measures = true;
        c.go(until - 120, {0, 0, kWalk.speed()});
        walks = std::max(walks, c.body_jump);
        c.body_jump = 0;
        w.world.get<an::Animator>(w.e)->speed = 0;
        c.go(60, {});
        stops = std::max(stops, c.body_jump);
    }
    std::printf("    the hips move %.1f mm a frame at most while it limps, %.1f as it stops\n", static_cast<double>(walks * 1000), static_cast<double>(stops * 1000));
    JAGE_CHECK(walks > 0.002f && stops < walks + 0.004f);
}

// Bug: the clock was booked for clips that do not follow it, and the feet slid by the difference.
JAGE_TEST(gait, a_clip_whose_time_comes_from_a_parameter_or_a_distance_keeps_its_time) {
    float unhurt = 0;
    for (const bool distance : {false, true}) for (const bool wounded : {false, true}) {
        Walker w(person(), kWalk);
        wound(limp("left"));
        an::Graph g;
        std::vector<std::string> issues;
        const std::string state = distance ? R"("distance":"stop")" : R"("time_parameter":"phase")";
        JAGE_CHECK(an::graph_from_json(parsed(R"({"format":"jage-anim-graph","name":"g","parameters":[{"name":"phase","type":"float"}],"motions":[{"name":"step","clip":"0000000000000093"}],"layers":[{"name":"Base","machine":{"name":"Base","default":"Step","states":[{"name":"Step","motion":0,)" + state + "}]}}]}"), g, issues));
        an::register_graph(kGraph, g);
        constexpr float kEnd = 0.95f;
        if (distance) {
            an::Clip clip = stepping(w.rig, "step", kWalk, true, true);
            clip.settings.loop = false;
            clip.markers.push_back({kEnd, "stop"});
            an::register_clip(kStep, clip);
            (void)w.world.set(w.e, an::DistanceMatch{});
        }
        w.world.get<an::Animator>(w.e)->apply_root_motion = distance;
        w.world.get<an::Animator>(w.e)->root_motion_mode = an::RootMotionMode::Expose;
        if (wounded) JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
        Course c{.w = w};
        c.put({}, 0);
        if (!distance) an::tick_world(w.world, 0);
        float phase = 0, rate = 0, tip = 0;
        // it brakes to a stand over the clip's way, and walks on evenly otherwise
        const float way = kEnd * kWalk.speed(), braking = 1.4f, first = std::sqrt(2 * braking * way);
        const int ticks = distance ? static_cast<int>(first / braking * 60) : 240;
        if (distance) w.world.get<an::DistanceMatch>(w.e)->braking = braking;
        for (int i = 0; i < ticks; ++i) {
            const float speed = distance ? first - braking * (static_cast<float>(i) + 0.5f) / 60 : kWalk.speed() * (0.7f + 0.3f * std::sin(static_cast<float>(i) * 0.1f));
            phase = part_of(phase + speed * static_cast<float>(kTick) / kWalk.stride);
            if (!distance) w.world.get<an::AnimatorState>(w.e)->parameters[0] = phase;
            else w.world.get<an::CapsuleMotion>(w.e)->velocity = {0, 0, speed};  // the way left is asked for with this tick's
            c.go(1, {0, 0, speed});
            if (wounded) rate = std::max(rate, std::abs(w.moves().step_rate - 1));
            const an::Pose pose = w.pose();
            tip = std::max(tip, std::atan2(pose[4].t.y - pose[7].t.y, 0.2f) * 57.29578f);
        }
        std::printf("    %s by %s: a standing foot slides %.1f mm, the clock is bent by %.2f, the hips tip %.1f degrees\n", wounded ? "limping" : "unhurt", distance ? "a distance" : "a parameter", static_cast<double>(c.slide * 1000), static_cast<double>(rate),
                    static_cast<double>(tip));
        if (!wounded) unhurt = c.slide;
        else JAGE_CHECK(c.slide < unhurt + 0.005f && rate == 0 && tip > 4);
    }
}

// Bug: the limp went on in a vault: a foot was pulled to the height of the ground and the body left the clip's way.
JAGE_TEST(gait, in_an_action_the_figure_moves_as_its_take_does) {
    std::vector<an::Pose> poses[2];
    float jump = 0;
    for (int wounded = 0; wounded < 2; ++wounded) {
        Walker w(person(), kWalk);
        wound(limp("left") + R"(,{"kind":"posture","hips_lower":0.1},{"kind":"balance","sway":3,"sway_seconds":2})");
        if (wounded == 1) JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
        Course c{.w = w, .measures = false};
        c.go(200, {0, 0, kWalk.speed()});
        (void)w.world.set(w.e, an::TraversalState{.active = true});
        w.world.get<an::AnimatorState>(w.e)->layers[0].time = w.world.get<an::AnimatorState>(w.e)->layers[0].previous_time = {};
        c.last_hips.reset();
        c.measures = true;
        for (int i = 0; i < 180; ++i) {
            c.go(1, {0, 0, kWalk.speed()});
            w.world.get<an::TraversalState>(w.e)->active = true;
            if (i >= 120) poses[wounded].push_back(w.pose());
            JAGE_CHECK(wounded == 0 || w.moves().step_rate == 1);
        }
        jump = c.body_jump;
    }
    float most = 0;
    for (std::size_t i = 0; i < poses[0].size(); ++i) for (std::size_t b = 0; b < poses[0][i].size(); ++b) most = std::max(most, an::length(an::sub(poses[0][i][b].t, poses[1][i][b].t)));
    std::printf("    %.2f mm apart at most after two seconds, the hips move %.1f mm a frame as it begins\n", static_cast<double>(most * 1000), static_cast<double>(jump * 1000));
    JAGE_CHECK(most < 0.001f && jump < 0.015f);
}

namespace {
constexpr std::uint64_t kTakes = 0x96;
constexpr Pace kLimp{1.1f, 1.0f, 0.5f, 0.05f};
// A figure a matcher moves the takes of: it stands, walks, and has a recorded limp.
void match(Walker& w, bool recorded) {
    std::vector<an::Clip> clips{stepping(w.rig, "stand", {1, 0, 0.62f, 0}, false, true), stepping(w.rig, "walk", w.pace, true, true)};
    if (recorded) clips.push_back(stepping(w.rig, "limp", kLimp, true, true));
    an::PoseDbDocument doc;
    doc.name = "takes";
    doc.horizons = matching_rig::kHorizons;
    doc.tags = {"ground", "limp"};
    std::vector<const an::Clip*> all;
    for (std::size_t i = 0; i < clips.size(); ++i) {
        all.push_back(&clips[i]);
        doc.clips.push_back({"0000000000000001", i == 2 ? 2u : 1u, true, 0, 0, 0});
    }
    an::PoseDatabase db;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(an::build_pose_database(doc, w.rig.bones, nullptr, all, db, warnings, error));
    an::register_pose_database(kTakes, db);
    an::MotionMatcher m;
    m.database.id = kTakes;
    m.tag_mask = 1;
    (void)w.world.set(w.e, m);
    w.world.get<an::Animator>(w.e)->apply_root_motion = true;
    w.world.get<an::Animator>(w.e)->root_motion_mode = an::RootMotionMode::Expose;
}
void wants(Walker& w, float speed) {
    auto& m = *w.world.get<an::MotionMatcher>(w.e);
    m.trajectory.clear();
    for (const float t : matching_rig::kHorizons) m.trajectory.push_back({t, {0, speed * t}, 0});
}
}  // namespace

JAGE_TEST(gait, at_20_and_at_144_frames_a_second_the_feet_stand_and_nothing_jumps) {
    for (const int rate : {20, 30, 144}) {
        std::array<float, 2> slide{}, hips{}, stop{};  // metres, metres a second
        for (std::size_t wounded = 0; wounded < 2; ++wounded) {
            Walker w(person(), kWalk);
            wound(limp("left"));
            Course c{.w = w, .rate = rate};
            const an::Vec3 on{0, 0, kWalk.speed()};
            c.go(60, on);
            if (wounded == 1) JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
            c.go(233, on);
            w.world.get<an::Animator>(w.e)->speed = 0;
            c.go(20, {});
            w.world.get<an::Animator>(w.e)->speed = 1;
            c.go(97, on);
            // it slows down, turns back and comes again, the clip by the speed; a clip played backwards is drawn at whole ticks
            for (const float to : {-1.0f, 1.0f}) for (int i = 1; rate < 60 && i <= 70; ++i) {
                const float share = to * std::clamp(static_cast<float>(i) / 8 - 1, -1.0f, 1.0f);
                w.world.get<an::Animator>(w.e)->speed = share;
                c.go(1, an::mul(on, share));
            }
            if (wounded == 1) JAGE_CHECK(an::take_modifier(w.world, w.e, kWound));
            c.go(120, on);
            slide[wounded] = c.slide, hips[wounded] = c.body_jump * static_cast<float>(rate);
        }
        for (std::size_t wounded = 0; wounded < 2; ++wounded) for (const int until : {187, 200, 213}) {
            Walker w(person(), kWalk);
            wound(limp("left"));
            match(w, false);
            if (wounded == 1) JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
            Course c{.w = w, .measures = false, .rate = rate};
            wants(w, kWalk.speed());
            c.go(until, {0, 0, kWalk.speed()});
            c.measures = true;
            wants(w, 0);
            c.go(90, {});
            stop[wounded] = std::max(stop[wounded], c.foot_jump * static_cast<float>(rate));
        }
        std::printf("    %d frames a second: a standing foot slides %.1f mm (%.1f unhurt), the hips go %.2f m/s beside the figure at most; as it stops a foot goes %.2f m/s (%.2f)\n", rate, static_cast<double>(slide[1] * 1000),
                    static_cast<double>(slide[0] * 1000), static_cast<double>(hips[1]), static_cast<double>(stop[1]), static_cast<double>(stop[0]));
        JAGE_CHECK(slide[1] < 0.005f && hips[1] < 2.2f && stop[1] < 2.2f * stop[0]);
    }
}

// Bug: with motion matching the lead of the body and the feet's places went in the frame the figure stopped.
JAGE_TEST(gait, a_figure_whose_takes_are_matched_limps_and_stops_without_a_jump) {
    float foot[2]{}, body[2]{}, slide = 0, tip = 0;
    for (int wounded = 0; wounded < 2; ++wounded) for (const int until : {187, 200, 213, 226}) {
        Walker w(person(), kWalk);
        wound(limp("left"));
        match(w, false);
        if (wounded == 1) JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
        Course c{.w = w, .measures = false};
        wants(w, kWalk.speed());
        std::array<std::optional<an::Vec3>, 2> stood{};
        for (int i = 0; i < until; ++i) {
            c.go(1, {0, 0, kWalk.speed()});
            const auto& mm = *w.world.get_read<an::MotionMatchState>(w.e);
            const an::Pose pose = w.pose();
            c.measures = i >= 120;
            if (i < 120) continue;
            JAGE_CHECK(mm.clip_index == 1);
            tip = std::max(tip, std::atan2(pose[4].t.y - pose[7].t.y, 0.2f) * 57.29578f);
            for (std::size_t l = 0; l < 2; ++l) {
                const float gone = part_of(static_cast<float>(jage::core::normalized(mm.clip_time)) - w.rig.legs[l].down);
                const an::Vec3 over = an::add(c.at, pose[static_cast<std::size_t>(w.rig.legs[l].foot)].t);
                if (!(gone > 0.03f && gone < kWalk.stays - 0.03f)) { stood[l].reset(); continue; }
                if (!stood[l]) stood[l] = over;
                if (wounded == 1) slide = std::max(slide, std::hypot(over.x - stood[l]->x, over.z - stood[l]->z));
            }
        }
        wants(w, 0);
        c.go(90, {});
        JAGE_CHECK(w.world.get_read<an::MotionMatchState>(w.e)->clip_index == 0);
        foot[wounded] = std::max(foot[wounded], c.foot_jump), body[wounded] = std::max(body[wounded], c.body_jump);
    }
    std::printf("    the hips tip %.1f degrees, a standing foot slides %.1f mm; as it limps and stops a foot moves %.1f mm a frame (%.1f unhurt) and the hips %.1f (%.1f)\n", static_cast<double>(tip), static_cast<double>(slide * 1000),
                static_cast<double>(foot[1] * 1000), static_cast<double>(foot[0] * 1000), static_cast<double>(body[1] * 1000), static_cast<double>(body[0] * 1000));
    JAGE_CHECK(tip > 4 && slide < 0.006f && foot[1] < 2.2f * foot[0] && body[1] < body[0] + 0.012f);
}

JAGE_TEST(gait, where_the_matcher_has_a_recorded_limp_the_computed_one_rests) {
    Walker w(person(), kWalk);
    match(w, true);
    wound(R"({"kind":"takes","tags":["limp"]},)" + limp("left", R"(,"only_without_takes":true)"));
    Course c{.w = w, .between = false};
    wants(w, kLimp.speed());
    c.go(90, {0, 0, kLimp.speed()});
    JAGE_CHECK(w.world.get_read<an::MotionMatchState>(w.e)->clip_index == 1);
    JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
    c.go(180, {0, 0, kLimp.speed()});
    const an::Clip take = stepping(w.rig, "limp", kLimp, true, true);
    float most = 0;
    for (int i = 0; i < 132; ++i) {
        c.go(1, {0, 0, kLimp.speed()});
        const auto& mm = *w.world.get_read<an::MotionMatchState>(w.e);
        JAGE_CHECK(mm.clip_index == 2 && w.moves().step_rate == 1);
        most = std::max(most, apart(w.pose(), pose_of(w.rig, take, part_of(static_cast<float>(jage::core::normalized(mm.clip_time))))));
    }
    std::printf("    %.2f mm apart at most\n", static_cast<double>(most * 1000));
    JAGE_CHECK(most < 0.0005f);
}

// Bug: in a take that ends, a foot no lift follows counted as in the air, and the cycle went round again after the last fall.
JAGE_TEST(gait, in_a_take_that_ends_the_last_stand_lasts_to_the_end) {
    const Rig rig = person();
    for (const bool marked : {true, false}) {
        an::Clip clip = stepping(rig, "stop", {1, 0.6f, 0.62f, 0.1f}, false);
        clip.settings.loop = false;
        an::ClipSteps steps;
        const std::array<int, 2> feet{rig.legs[0].foot, rig.legs[1].foot};
        if (marked) {
            clip.markers = {{0.2f, "plant.L"}, {0.25f, "lift.R"}, {0.55f, "plant.R"}};
            steps = an::find_steps(clip, an::bind_clip(clip, rig.bones), rig.bones, feet);
        } else {  // the foot goes back, and stands from then on
            an::ClipSource src;
            src.name = "stop";
            src.duration = 1;
            src.sample_rate = 60;
            for (std::size_t l = 0; l < 2; ++l) {
                an::BoneCurves c;
                c.bone = rig.bones.names[static_cast<std::size_t>(rig.legs[l].foot)];
                c.has_t = true;
                const float down = l == 0 ? 0.2f : 0.55f, y = rig.bones.rest[static_cast<std::size_t>(rig.legs[l].foot)].t.y;
                for (int k = 0; k <= 60; ++k) {
                    const float at = static_cast<float>(k) / 60, air = std::clamp(1 - at / down, 0.0f, 1.0f), back = std::clamp((at - down) / 0.25f, 0.0f, 1.0f);
                    c.t[0].keys.push_back({at, 0, 0, 0, false});
                    c.t[1].keys.push_back({at, y + 0.2f * std::sin(3.14159265f * air), 0, 0, false});
                    c.t[2].keys.push_back({at, 0.3f - 0.5f * air - 0.3f * back, 0, 0, false});
                }
                src.bones.push_back(c);
            }
            clip = an::compress(src, {}, &rig.bones);
            steps = an::find_steps(clip, an::bind_clip(clip, rig.bones), rig.bones, feet);
        }
        float left = 0, right = 0, flight = 0, before = 0;
        int loads = 0;
        for (int k = 0; k <= 60; ++k) {
            const float at = static_cast<float>(k) / 60;
            an::StepCycle c;
            JAGE_CHECK(an::step_cycle(steps, at, c));
            if (at > 0.24f) left = std::max(left, an::aloft(c.feet[0], c.at));
            if (at > 0.59f) right = std::max(right, an::aloft(c.feet[1], c.at));
            if (at > 0.3f && at < 0.5f) flight = std::max(flight, an::aloft(c.feet[1], c.at));
            const float load = an::carries(c.feet[0], c.at);
            if (at > 0.21f) { loads += load > 0.05f && before <= 0.05f ? 1 : 0; before = load; }
        }
        std::printf("    %s: the left foot is %.2f and the right one %.2f of its way through the air after its fall, %.2f before it; the left leg takes the weight %d times\n", marked ? "marked" : "found",
                    static_cast<double>(left), static_cast<double>(right), static_cast<double>(flight), loads);
        JAGE_CHECK(left == 0 && right == 0 && flight > 0.3f && loads == 1);
    }
}

// Bug: two of the places for legs were taken by the feet of an avatar a creature does not have, so of eight legs two went as their clip.
JAGE_TEST(gait, a_figure_with_eight_legs_limps_on_the_last_one_too) {
    Rig rig = creature();
    for (int i = 0; i < 4; ++i) {
        const float x = i % 2 == 0 ? 0.13f : -0.13f, z = i < 2 ? 0.25f : 0.45f;
        const int thigh = static_cast<int>(rig.bones.names.size());
        for (const char* part : {"", "Shin", "Paw"}) {
            rig.bones.names.push_back("Middle" + std::to_string(i) + part);
            rig.bones.parents.push_back(*part == 0 ? 1 : static_cast<int>(rig.bones.names.size()) - 2);
            rig.bones.rest.push_back({*part == 0 ? an::Vec3{x, 0, z} : an::Vec3{0, -0.35f, 0}, {}, {1, 1, 1}});
        }
        rig.legs.push_back({thigh, thigh + 1, thigh + 2, 0.125f + 0.25f * static_cast<float>(i)});
    }
    const Pace pace{0.9f, 0.6f, 0.62f, 0.08f};
    Walker w(rig, pace, false);
    an::FootPlacement paws{.enabled = false};
    for (const Leg& l : rig.legs) paws.legs.push_back({schema::intern(rig.bones.names[static_cast<std::size_t>(l.foot)]), {}});
    (void)w.world.set(w.e, paws);
    wound(R"({"kind":"gait","leg":"Middle3Paw","lift":[1,0]})");
    w.go(60);
    const auto highest = [&](std::size_t leg) {
        float low = 9, high = -9;
        w.go(60, [&](float) { const float y = w.pose()[static_cast<std::size_t>(rig.legs[leg].foot)].t.y; low = std::min(low, y), high = std::max(high, y); });
        return high - low;
    };
    const float before = highest(7);
    JAGE_CHECK(an::put_modifier(w.world, w.e, kWound));
    w.go(60);
    const float after = highest(7), other = highest(6);
    std::printf("    its last foot goes %.0f mm up, %.0f unhurt, the one beside it %.0f\n", static_cast<double>(after * 1000), static_cast<double>(before * 1000), static_cast<double>(other * 1000));
    JAGE_CHECK(before > 0.06f && after < 0.015f && other > 0.06f);
}

JAGE_TEST(gait, what_gait_and_posture_cost_a_figure) {
    constexpr int kFigures = 200, kTicks = 120;
    const std::string posture = R"({"kind":"posture","forward":10,"hips_lower":0.05})";
    struct Case { const char* name; std::string parts; };
    for (const Case& c : {Case{"no modifier", ""}, Case{"a gait", limp("left")}, Case{"a posture", posture}, Case{"both", limp("left") + "," + posture},
                          Case{"a stagger without takes", R"({"kind":"flinch","seconds":5,"trunk":10},{"kind":"stagger","way":8,"seconds":5,"lean":10})"}}) {
        Walker w(person(), kWalk);
        if (!c.parts.empty()) wound(c.parts);
        std::vector<ecs::Entity> all{w.e};
        while (all.size() < static_cast<std::size_t>(kFigures)) {
            all.push_back(w.world.create<sc::Transform, an::Animator, an::CapsuleMotion>());
            *w.world.get<an::Animator>(all.back()) = *w.world.get_read<an::Animator>(w.e);
            *w.world.get<an::CapsuleMotion>(all.back()) = *w.world.get_read<an::CapsuleMotion>(w.e);
        }
        w.go(5);
        if (!c.parts.empty()) for (const ecs::Entity e : all) JAGE_CHECK(an::put_modifier(w.world, e, kWound));
        w.go(60);
        std::int64_t tick = 0, modifiers = 0, frame = 0;
        for (int i = 0; i < kTicks; ++i) {
            const std::int64_t t0 = jage::platform::monotonic_ns();
            an::tick_world(w.world, kTick);
            const std::int64_t t1 = jage::platform::monotonic_ns();
            an::tick_modifiers(w.world, kTick);
            const std::int64_t t2 = jage::platform::monotonic_ns();
            an::present_world(w.world, 1, static_cast<float>(kTick));
            tick += t1 - t0, modifiers += t2 - t1, frame += jage::platform::monotonic_ns() - t2;
        }
        const double each = 1.0 / (kFigures * kTicks);
        std::printf("    %s on each of %d figures: a figure's tick %.0f ns, its modifiers %.0f ns, its frame %.0f ns\n", c.name, kFigures, static_cast<double>(tick) * each, static_cast<double>(modifiers) * each, static_cast<double>(frame) * each);
    }
}
