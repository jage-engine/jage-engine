// Movement modifiers: their documents, their clocks, what happens when several lie on a figure, and what they do to its pose.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "matching_rig.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/system.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

namespace an = jage::animation;
namespace ecs = jage::ecs;
namespace js = jage::core::json;
namespace sc = jage::scene;
namespace schema = jage::schema;

struct LegHealth { float left = 100; };
JAGE_COMPONENT(LegHealth, 1) { JAGE_FIELD(left); }

namespace {

constexpr double kTick = 1.0 / 60;
constexpr std::uint64_t kGraph = 0x61, kAvatar = 0x62, kStandClip = 0x63, kWalkClip = 0x64, kLeanClip = 0x65, kBowClip = 0x66, kLimpClip = 0x67;
constexpr std::uint64_t kLean = 0x71, kBow = 0x72, kThird = 0x73;
constexpr int kSpine = 2, kLeftLeg = 4;

js::Value parsed(const std::string& text) {
    js::Value v;
    js::ParseError error;
    JAGE_CHECK(js::parse(text, v, error));
    return v;
}
an::MoveModifier modifier(const std::string& fields) {
    an::MoveModifier m;
    std::vector<std::string> issues;
    JAGE_CHECK(an::modifier_from_json(parsed("{\"format\":\"jage-move-modifier\",\"name\":\"m\"," + fields + "}"), m, issues));
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(issues.empty());
    return m;
}
void document(std::uint64_t id, const std::string& fields) { an::register_modifier(id, modifier(fields)); }
std::string hex(std::uint64_t id) {
    char text[20];
    std::snprintf(text, sizeof text, "\"%016llx\"", static_cast<unsigned long long>(id));
    return text;
}
std::string layer(std::uint64_t clip, const std::string& more = "") { return "{\"kind\":\"layer\",\"clip\":" + hex(clip) + more + "}"; }

// One bone turned about x by `degrees`, or swung by a sine with it.
an::Clip turned(const char* name, const char* bone, float degrees, float duration, bool swings, float left = -1, float right = -1, int claps = 0) {
    an::ClipSource src;
    src.name = name;
    src.duration = duration;
    src.sample_rate = 60;
    src.settings.loop = true;
    an::BoneCurves b;
    b.bone = bone;
    b.has_r = true;
    const int frames = static_cast<int>(duration * 60 + 0.5f);
    for (int k = 0; k <= frames; ++k) {
        const float t = static_cast<float>(k) / 60, share = swings ? std::sin(6.2831853f * t / duration) : 1.0f;
        const an::Quat q = an::qaxis_angle({1, 0, 0}, degrees * share * 0.01745329252f);
        const float v[] = {q.x, q.y, q.z, q.w};
        for (std::size_t c = 0; c < 4; ++c) b.r[c].keys.push_back({t, v[c], 0, 0, false});
    }
    src.bones.push_back(b);
    for (int k = 0; k < claps; ++k) src.events.push_back({duration * (static_cast<float>(k) + 0.5f) / static_cast<float>(claps), "clap", 0, 0, {}});
    if (left >= 0) src.markers = {{left, "plant.L"}, {right, "plant.R"}};
    const an::Skeleton rig = matching_rig::biped();
    return an::compress(src, {}, &rig);
}

// A figure of the neutral rig in a graph with a state `Stand` and a state `Walk`.
struct Figure {
    ecs::World world;
    ecs::Entity e;
    void (*heard)(Figure&) = nullptr;  // after every tick
    explicit Figure(const std::string& state_parts = "") {
        an::reset_system();
        an::link_animation_components();
        an::Avatar avatar;
        avatar.name = "figure";
        avatar.skeleton = matching_rig::biped();
        an::register_avatar(kAvatar, avatar);
        an::register_clip(kStandClip, turned("stand", "Head", 0, 1, false));
        an::register_clip(kWalkClip, turned("walk", "LeftUpperLeg", 30, 1, true, 0.1f, 0.6f));
        an::register_clip(kLeanClip, turned("lean", "Spine", 60, 1, false));
        an::register_clip(kBowClip, turned("bow", "Spine", -40, 1, false));
        an::register_clip(kLimpClip, turned("limp", "LeftUpperLeg", 10, 1.5f, true, 0.3f, 1.2f));
        an::Graph g;
        std::vector<std::string> issues;
        const std::string text = R"({"format":"jage-anim-graph","name":"g","parameters":[{"name":"walks","type":"bool"}],
            "motions":[{"name":"stand","clip":)" + hex(kStandClip) + R"(},{"name":"walk","clip":)" + hex(kWalkClip) + R"(}],
            "layers":[{"name":"Base","machine":{"name":"Base","default":"Stand","states":[
                {"name":"Stand","motion":0,"transitions":[{"destination":"Walk","conditions":[{"mode":"If","parameter":"walks"}],"duration":0.25}]},
                {"name":"Walk","motion":1)" + state_parts + R"(,"transitions":[{"destination":"Stand","conditions":[{"mode":"IfNot","parameter":"walks"}],"duration":0.25}]}]}}]})";
        JAGE_CHECK(an::graph_from_json(parsed(text), g, issues));
        for (const std::string& i : issues) std::printf("    graph: %s\n", i.c_str());
        an::register_graph(kGraph, g);
        e = world.create<sc::Transform, an::Animator, an::CapsuleMotion>();
        auto& a = *world.get<an::Animator>(e);
        a.graph.id = kGraph;
        a.avatar.id = kAvatar;
    }
    void walk(bool on) {
        std::vector<std::string> issues;
        const auto def = an::definition_of(world, e, &issues);
        JAGE_CHECK(def != nullptr);
        (void)an::set_parameter(*def, *an::state_of(world, e), 0, on ? 1.0f : 0.0f);
        world.get<an::CapsuleMotion>(e)->velocity = {0, 0, on ? 2.0f : 0.0f};
    }
    void tick(int n = 1) {
        for (int i = 0; i < n; ++i) {
            an::tick_world(world, kTick);
            an::tick_modifiers(world, kTick);
            an::present_world(world, 1, static_cast<float>(kTick));
            if (heard != nullptr) heard(*this);
        }
    }
    [[nodiscard]] const an::MoveModifiers& moves() const { return *world.get_read<an::MoveModifiers>(e); }
    // Degrees a bone is turned about x against the rest.
    [[nodiscard]] float angle(int bone) const {
        const an::Pose pose = an::last_pose(world, e);
        JAGE_CHECK(pose.size() == matching_rig::biped().size());
        if (pose.empty()) return 0;
        const an::Quat q = pose[static_cast<std::size_t>(bone)].r;
        return 2 * std::asin(std::clamp(q.x, -1.0f, 1.0f)) / 0.01745329252f;
    }
    [[nodiscard]] int events(const char* name) const {
        int n = 0;
        for (const an::AnimationEventRecord& r : world.get_read<an::AnimationEvents>(e)->events) n += schema::intern_text(r.name) == name ? 1 : 0;
        return n;
    }
};
bool near(float a, float b, float within) { return std::abs(a - b) <= within; }
std::string moves_text(const ecs::World& w, ecs::Entity e) { return js::write(schema::to_json(*schema::find_type("MoveModifiers"), w.get_read<an::MoveModifiers>(e))); }
std::string moves_text(const Figure& f) { return moves_text(f.world, f.e); }
constexpr const char* kSignals = R"({"kind":"signal","event":"on"},{"kind":"signal","event":"off","at":"end"})";

// What a tick leaves: the hash of the world and what the figure told in it.
struct Tale {
    std::uint64_t hash = 0;
    std::string told;
    bool operator==(const Tale&) const = default;
};
Tale tale_of_a_tick(ecs::World& w, ecs::Entity e) {
    an::tick_world(w, kTick);
    an::tick_modifiers(w, kTick);
    const auto* events = w.get_read<an::AnimationEvents>(e);
    return {ecs::world_hash(w), events != nullptr ? js::write(schema::to_json(*schema::find_type("AnimationEvents"), events)) : std::string()};
}
// Stand and Walk, one entered with `walks`; Walk entered again from itself, over 0.1 s with `again` and at once with `at_once`; the state of a second layer carries parts too.
void turning_graph(std::uint64_t id, const std::string& seconds, const std::string& names) {
    an::Graph g;
    std::vector<std::string> issues;
    const std::string parts = std::string(R"(,"parts":[)") + kSignals + "]";
    const std::string text = R"({"format":"jage-anim-graph","name":"g","parameters":[{"name":"walks","type":"Bool"},{"name":"again","type":"Trigger"},{"name":"at_once","type":"Trigger"}],
        "motions":[{"name":"stand","clip":)" + hex(kStandClip) + R"(},{"name":"walk","clip":)" + hex(kWalkClip) + R"(}],
        "layers":[{"name":"Base","machine":{"name":"Base","default":"Stand)" + names + R"(","any_state":[
            {"destination":"Walk)" + names + R"(","conditions":[{"mode":"If","parameter":"again"}],"duration":0.1,"interruption":"Source"},
            {"destination":"Walk)" + names + R"(","conditions":[{"mode":"If","parameter":"at_once"}],"duration":0}],"states":[
            {"name":"Stand)" + names + R"(","motion":0,"transitions":[{"destination":"Walk)" + names + R"(","conditions":[{"mode":"If","parameter":"walks"}],"duration":)" + seconds + R"(,"interruption":"Destination"}]},
            {"name":"Walk)" + names + R"(","motion":1)" + parts + R"(,"transitions":[{"destination":"Stand)" + names + R"(","conditions":[{"mode":"IfNot","parameter":"walks"}],"duration":)" + seconds + R"(}]}]}},
            {"name":"Arms","weight":1,"machine":{"name":"Arms","default":"Tired","states":[{"name":"Tired","motion":0,"parts":[{"kind":"signal","event":"raised"},{"kind":"signal","event":"lowered","at":"end"}]}]}}]})";
    JAGE_CHECK(an::graph_from_json(parsed(text), g, issues));
    for (const std::string& i : issues) std::printf("    graph: %s\n", i.c_str());
    JAGE_CHECK(issues.empty());
    an::register_graph(id, g);
}
enum Turns { Walks, Again, AtOnce };
void turn(ecs::World& w, ecs::Entity e, Turns parameter, bool on) {
    w.get<an::AnimatorState>(e)->parameters[static_cast<std::size_t>(parameter)] = on ? 1.0f : 0.0f;
    if (parameter == Walks) w.get<an::CapsuleMotion>(e)->velocity = {0, 0, on ? 2.0f : 0.0f};
}

}  // namespace

JAGE_TEST(movement, a_document_reads_and_writes_its_short_forms_and_keeps_a_part_it_does_not_know) {
    an::link_animation_components();
    const std::string text = R"({"format":"jage-move-modifier","version":1,"name":"leg","group":"leg_left","rank":20,"in":0.25,"hold":{"steps":4},"out":0.75,"again":"stronger",
        "strength_from":{"component":"LegHealth","field":"left","from":100.0,"to":0.0},
        "parts":[{"kind":"pace","walk":[1.0,0.75],"run":[[0.0,1.0],[0.5,0.75],[1.0,0.25]],"turning":0.5,"not_possible":["sprint","jump"],"from":0.25},
                 {"kind":"swims","depth":2},
                 {"kind":"signal","event":"breath","at":"left_foot_down","while":"moving","only_without_takes":true}]})";
    an::MoveModifier m;
    std::vector<std::string> issues;
    JAGE_CHECK(an::modifier_from_json(parsed(text), m, issues));
    JAGE_CHECK(issues.size() == 1 && issues[0].find("part 2") != std::string::npos && issues[0].find("swims") != std::string::npos);
    JAGE_CHECK(m.parts.size() == 3 && m.parts[1].kind == nullptr && m.hold == an::ModifierHold::Steps && m.hold_steps == 4 && m.again == an::ModifierAgain::Stronger);
    const auto& pace = *static_cast<const an::PacePart*>(m.parts[0].fields.get());
    JAGE_CHECK(near(pace.walk.at(0.5f), 0.875f, 1e-6f) && near(pace.run.at(0.75f), 0.5f, 1e-6f) && pace.turning.at(0.3f) == 0.5f && pace.sprint.at(1) == 1 && pace.not_possible.size() == 2);
    const std::string written = js::write(an::modifier_to_json(m));
    JAGE_CHECK(written == js::write(parsed(text)));
    for (const char* wrong : {R"({"kind":"pace","from":2})", R"({"kind":"pace","while":"flying"})", R"({"kind":"pace","walk":"fast"})", R"({"kind":"signal","at":"noon"})", R"({"walk":1})", "3"}) {
        an::MovePart part;
        std::string error;
        JAGE_CHECK(!an::part_from_json(parsed(wrong), part, error) && !error.empty());
    }
}

JAGE_TEST(movement, a_modifier_comes_in_changes_and_goes_out_without_a_jump_of_the_pose) {
    Figure f;
    document(kLean, R"("in":0.25,"out":0.5,"parts":[)" + layer(kLeanClip) + "]");
    f.tick(5);
    JAGE_CHECK(!f.world.has<an::MoveModifiers>(f.e));
    const an::Pose plain = an::last_pose(f.world, f.e);
    float last = f.angle(kSpine), most = 0;
    const auto run = [&](int ticks) {
        for (int i = 0; i < ticks; ++i) {
            f.tick();
            most = std::max(most, std::abs(f.angle(kSpine) - last));
            last = f.angle(kSpine);
        }
    };
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    run(7);
    JAGE_CHECK(last > 10 && last < 50);
    run(8);
    JAGE_CHECK(near(last, 60, 0.1f));
    JAGE_CHECK(an::set_modifier_strength(f.world, f.e, kLean, 0.5f));
    run(8);
    JAGE_CHECK(near(last, 30, 0.1f) && near(an::modifier_strength(f.world, f.e, kLean), 0.5f, 1e-5f));
    JAGE_CHECK(an::take_modifier(f.world, f.e, kLean) && !an::take_modifier(f.world, f.e, kLean));
    run(10);
    // put on again while it goes out it comes back from where it is
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean) && last > 5 && last < 29);
    run(20);
    JAGE_CHECK(near(last, 60, 0.1f));
    JAGE_CHECK(an::take_modifier(f.world, f.e, kLean));
    run(31);
    // 60 degrees within 0.25 s at one and a half times the mean speed are 6 a tick
    JAGE_CHECK(most <= 6.2f);
    const an::Pose after = an::last_pose(f.world, f.e);
    JAGE_CHECK(f.moves().active.empty() && f.moves().clock == 0 && std::memcmp(plain.data(), after.data(), plain.size() * sizeof(an::Bone)) == 0);
}

JAGE_TEST(movement, pace_factors_multiply_down_to_the_lowest_speed) {
    Figure f;
    document(kLean, R"("in":0,"parts":[{"kind":"pace","walk":[1,0.5],"run":[1,0.5]}])");
    document(kBow, R"("in":0,"parts":[{"kind":"pace","walk":0.4,"acceleration":0.5}])");
    JAGE_CHECK(an::pace_of(f.world, f.e).walk == 1);
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean, {.strength = 0.5f}) && an::put_modifier(f.world, f.e, kBow));
    f.world.get<an::MoveModifiers>(f.e)->lowest_speed = 0.7f;
    f.tick(2);
    const an::MovePace p = an::pace_of(f.world, f.e);
    JAGE_CHECK(near(p.walk, 0.3f, 1e-5f) && near(p.run, 0.75f, 1e-5f) && p.sprint == 1 && near(p.acceleration, 0.5f, 1e-6f));
    JAGE_CHECK(near(p.speed(2, p.walk), 0.7f, 1e-6f) && near(p.speed(4, p.run), 3, 1e-5f) && p.speed(0.5f, p.walk) == 0.5f);
}

JAGE_TEST(movement, one_that_says_not_possible_is_enough) {
    Figure f;
    document(kLean, R"("in":0.2,"out":0.2,"parts":[{"kind":"pace","not_possible":["sprint"],"from":0.3}])");
    document(kBow, R"("in":0,"parts":[{"kind":"pace"}])");
    JAGE_CHECK(an::put_modifier(f.world, f.e, kBow) && an::put_modifier(f.world, f.e, kLean, {.strength = 0.2f}));
    f.tick(20);
    JAGE_CHECK(an::pace_of(f.world, f.e).can(an::MoveAbility::Sprint));  // below its `from`
    JAGE_CHECK(an::set_modifier_strength(f.world, f.e, kLean, 0.6f));
    f.tick(20);
    const an::MovePace p = an::pace_of(f.world, f.e);
    JAGE_CHECK(!p.can(an::MoveAbility::Sprint) && p.can(an::MoveAbility::Jump) && p.can(an::MoveAbility::Climb));
}

JAGE_TEST(movement, of_two_layers_on_a_region_the_higher_rank_shows_and_the_newer_one_at_the_same_rank) {
    Figure f;
    document(kLean, R"("rank":2,"in":0.2,"out":0.2,"parts":[)" + layer(kLeanClip) + "]");
    document(kBow, R"("rank":1,"in":0.2,"out":0.2,"parts":[)" + layer(kBowClip) + "]");
    document(kThird, R"("rank":2,"in":0.2,"out":0.2,"parts":[)" + layer(kBowClip) + "]");
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    f.tick(20);
    JAGE_CHECK(an::put_modifier(f.world, f.e, kBow));
    f.tick(20);
    JAGE_CHECK(near(f.angle(kSpine), 60, 0.1f));  // the lower one that came later
    JAGE_CHECK(an::put_modifier(f.world, f.e, kThird));
    f.tick(6);
    JAGE_CHECK(f.angle(kSpine) < 58 && f.angle(kSpine) > -38);  // the one below fades
    f.tick(14);
    JAGE_CHECK(near(f.angle(kSpine), -40, 0.1f));
    JAGE_CHECK(an::take_modifier(f.world, f.e, kThird));
    f.tick(20);
    JAGE_CHECK(near(f.angle(kSpine), 60, 0.1f));
}

JAGE_TEST(movement, a_part_that_does_not_show_says_why) {
    Figure f;
    const auto why = [&](std::uint64_t id, std::uint32_t part) {
        const std::vector<an::PartOnFigure> on = an::parts_on(f.world, f.e);
        const auto at = std::ranges::find_if(on, [&](const an::PartOnFigure& p) { return p.modifier == id && p.part == part; });
        JAGE_CHECK(at != on.end());
        return at != on.end() ? std::pair{at->rests, at->by} : std::pair{an::PartRests::Off, std::uint64_t{0}};
    };
    using Rests = an::PartRests;
    using Why = std::pair<Rests, std::uint64_t>;
    document(kLean, R"("group":"leg","rank":1,"in":0.1,"out":0.5,"parts":[)" + layer(kLeanClip) + R"(,{"kind":"pace","walk":0.5},{"kind":"pace","walk":0.5,"from":0.8},{"kind":"pace","walk":0.5,"while":"moving"},{"kind":"pace","walk":0.5,"enabled":false}])");
    document(kBow, R"("rank":2,"in":0.1,"out":0.1,"parts":[)" + layer(kBowClip) + "]");
    document(kThird, R"("group":"leg","in":0.1,"out":0.1,"parts":[{"kind":"takes","replace":[{"clip":)" + hex(kWalkClip) + R"(,"with":)" + hex(kLimpClip) + R"(}]},{"kind":"pace","walk":0.9,"only_without_takes":true}])");
    JAGE_CHECK(an::parts_on(f.world, f.e).empty() && an::put_modifier(f.world, f.e, kLean, {.strength = 0.5f}));
    f.tick(20);
    JAGE_CHECK(an::parts_on(f.world, f.e).size() == 5);
    JAGE_CHECK(why(kLean, 0) == Why(Rests::Works, 0) && why(kLean, 1) == Why(Rests::Works, 0) && why(kLean, 2) == Why(Rests::BelowFrom, 0) && why(kLean, 3) == Why(Rests::While, 0) && why(kLean, 4) == Why(Rests::Off, 0));
    JAGE_CHECK(an::put_modifier(f.world, f.e, kBow));
    f.tick(20);
    JAGE_CHECK(why(kLean, 0) == Why(Rests::Covered, kBow) && why(kLean, 1) == Why(Rests::Works, 0) && why(kBow, 0) == Why(Rests::Works, 0));
    JAGE_CHECK(an::put_modifier(f.world, f.e, kThird));  // stronger, of the same group
    f.walk(true);
    f.tick(90);
    JAGE_CHECK(why(kLean, 1) == Why(Rests::WaitsInGroup, kThird) && why(kThird, 0) == Why(Rests::Works, 0) && why(kThird, 1) == Why(Rests::BesideTake, kThird));
    JAGE_CHECK(an::take_modifier(f.world, f.e, kThird) && an::take_modifier(f.world, f.e, kLean));
    f.tick(2);
    JAGE_CHECK(why(kThird, 1).first == Rests::GoesOut);
    JAGE_CHECK(std::ranges::none_of(an::parts_on(f.world, f.e), [](const an::PartOnFigure& p) { return p.modifier == kLean; }));  // it waited at nothing
}

JAGE_TEST(movement, a_layer_by_half_stands_by_half_in_every_frame_of_a_tick) {
    Figure f;
    document(kLean, R"("in":0,"parts":[)" + layer(kLeanClip, R"(,"weight":0.5)") + "]");
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    f.tick(3);
    for (int i = 0; i < 4; ++i) {
        JAGE_CHECK(near(f.angle(kSpine), 30, 0.1f));
        an::present_world(f.world, 1, 0);
    }
}

JAGE_TEST(movement, of_a_group_the_stronger_one_works_and_the_other_comes_back) {
    Figure f;
    document(kLean, R"("group":"leg","in":0.2,"out":0.2,"parts":[)" + layer(kLeanClip) + R"(,{"kind":"pace","walk":[1,0.5]}])");
    document(kBow, R"("group":"leg","in":0.2,"out":0.2,"parts":[{"kind":"pace","walk":[1,0.8]}])");
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean, {.strength = 0.6f}));
    f.tick(20);
    JAGE_CHECK(an::put_modifier(f.world, f.e, kBow, {.strength = 0.4f}));
    f.tick(20);
    JAGE_CHECK(near(an::pace_of(f.world, f.e).walk, 0.7f, 1e-4f) && an::modifier_strength(f.world, f.e, kBow) == 0);
    JAGE_CHECK(an::set_modifier_strength(f.world, f.e, kBow, 0.9f));
    f.tick(25);
    JAGE_CHECK(near(an::pace_of(f.world, f.e).walk, 0.82f, 1e-4f) && near(f.angle(kSpine), 0, 0.1f));
    JAGE_CHECK(an::take_modifier(f.world, f.e, kBow));
    f.tick(20);
    JAGE_CHECK(near(an::pace_of(f.world, f.e).walk, 0.7f, 1e-4f) && f.moves().active.size() == 1);
}

JAGE_TEST(movement, put_on_again_it_does_what_its_document_says) {
    Figure f;
    struct Case { const char* again; float strength[3]; };
    for (const Case& c : {Case{"refresh", {0.6f, 0.3f, 0.9f}}, Case{"stronger", {0.6f, 0.6f, 0.9f}}, Case{"add", {0.6f, 0.9f, 1.0f}}, Case{"ignore", {0.6f, 0.6f, 0.6f}}}) {
        document(kLean, R"("in":0,"out":0,"hold":0.5,"again":")" + std::string(c.again) + R"(","parts":[{"kind":"pace","walk":[1,0]}])");
        int at = 0;
        for (const float strength : {0.6f, 0.3f, 0.9f}) {
            JAGE_CHECK(an::put_modifier(f.world, f.e, kLean, {.strength = strength}));
            f.tick(2);
            JAGE_CHECK(near(an::modifier_strength(f.world, f.e, kLean), c.strength[at++], 1e-5f) && f.moves().active.size() == 1);
        }
        // the hold runs from the last time it counted: 0.5 s are 30 ticks
        const bool ignored = std::string_view(c.again) == "ignore";
        f.tick(ignored ? 23 : 27);
        JAGE_CHECK(f.moves().active.size() == 1);
        f.tick(3);
        JAGE_CHECK(f.moves().active.empty());
    }
}

JAGE_TEST(movement, a_component_field_holds_the_strength) {
    Figure f;
    document(kLean, R"("in":0.1,"out":0.1,"strength_from":{"component":"LegHealth","field":"left","from":100,"to":0},"parts":[{"kind":"pace","walk":[1,0.5]}])");
    (void)f.world.set(f.e, LegHealth{});
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    f.tick(10);
    JAGE_CHECK(f.moves().active.empty() && f.moves().clock == 0 && an::pace_of(f.world, f.e).walk == 1);
    f.world.get<LegHealth>(f.e)->left = 40;
    f.tick(10);
    JAGE_CHECK(near(an::pace_of(f.world, f.e).walk, 0.7f, 1e-4f) && !an::set_modifier_strength(f.world, f.e, kLean, 1));
    f.world.get<LegHealth>(f.e)->left = 80;
    f.tick(10);
    JAGE_CHECK(near(an::pace_of(f.world, f.e).walk, 0.9f, 1e-4f));
    f.world.get<LegHealth>(f.e)->left = 100;
    f.tick(10);
    JAGE_CHECK(an::pace_of(f.world, f.e).walk == 1 && f.moves().clock == 0);
    f.world.get<LegHealth>(f.e)->left = 0;
    f.tick(10);
    JAGE_CHECK(an::take_modifier(f.world, f.e, kLean));
    f.tick(10);
    JAGE_CHECK(f.moves().active.empty() && f.moves().follows.empty());
}

JAGE_TEST(movement, a_layer_in_step_puts_its_feet_down_with_the_figure) {
    Figure f;
    document(kLean, R"("in":0.2,"parts":[)" + layer(kLimpClip, R"(,"in_step":true)") + "]");
    f.walk(true);
    f.tick(70);
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    const an::Clip limp = turned("limp", "LeftUpperLeg", 10, 1.5f, true, 0.3f, 1.2f);
    for (int i = 0; i < 150; ++i) {
        f.tick();
        double phase = 0;
        JAGE_CHECK(f.moves().layers.size() == 1);
        const float seconds = static_cast<float>(jage::core::local_time(f.moves().layers[0].state.time)) * limp.duration;
        JAGE_CHECK(an::step_phase(limp, seconds, phase));
        const double off = phase - static_cast<double>(f.moves().phase);
        JAGE_CHECK(std::abs(off - std::round(off)) < 0.01);
    }
}

// Of a pair of steps the healthy left foot stands 0.6, the wounded one a sixth.
JAGE_TEST(movement, a_layer_on_the_legs_brings_its_own_foot_falls) {
    Figure f;
    an::Clip walk = turned("walk", "LeftUpperLeg", 30, 1, true), limp = turned("limp", "LeftUpperLeg", 10, 1.5f, true);
    walk.markers = {{0.1f, "plant.L"}, {0.2f, "lift.R"}, {0.6f, "plant.R"}, {0.7f, "lift.L"}};
    limp.markers = {{0.3f, "plant.L"}, {0.45f, "lift.R"}, {0.6f, "lift.L"}, {1.2f, "plant.R"}};
    an::register_clip(kWalkClip, walk);
    an::register_clip(kLimpClip, limp);
    JAGE_CHECK(f.world.add(f.e, ecs::type_id<an::FootLock>()));
    f.world.get<an::FootLock>(f.e)->source = an::FootContactSource::Markers;
    document(kLean, R"("in":0.1,"out":0.1,"parts":[)" + layer(kLimpClip, R"(,"in_step":true)") + "]");
    f.walk(true);
    f.tick(70);
    const auto stands = [&] {
        int left = 0;
        for (int i = 0; i < 60; ++i) {
            f.tick();
            std::array<float, 2> contact{};
            JAGE_CHECK(an::foot_contacts(f.world, f.e, contact));
            left += contact[0] > 0.5f ? 1 : 0;
        }
        return left;
    };
    JAGE_CHECK(std::abs(stands() - 36) <= 1);
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    f.tick(60);
    const int wounded = stands();
    std::printf("    the left foot stands %d of 60 ticks under the layer\n", wounded);
    JAGE_CHECK(std::abs(wounded - 10) <= 1);
    JAGE_CHECK(an::take_modifier(f.world, f.e, kLean));
    f.tick(60);
    JAGE_CHECK(std::abs(stands() - 36) <= 1);
}

JAGE_TEST(movement, a_signal_comes_at_the_start_with_the_steps_and_at_the_end) {
    Figure f;
    document(kLean, R"("in":0,"out":0.1,"hold":{"steps":4},"parts":[{"kind":"signal","event":"on"},{"kind":"signal","event":"off","at":"end"},{"kind":"signal","event":"step","at":"left_foot_down"}])");
    f.walk(true);
    f.tick(70);
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    int on = 0, off = 0, steps = 0;
    for (int i = 0; i < 200; ++i) {
        f.tick();
        on += f.events("on");
        off += f.events("off");
        steps += f.events("step");
    }
    std::printf("    %d at the start, %d with the left foot, %d at the end\n", on, steps, off);
    JAGE_CHECK(on == 1 && off == 1 && steps == 2 && f.moves().active.empty());
}

JAGE_TEST(movement, a_clip_plays_in_the_place_of_another_and_parts_that_stand_in_for_it_rest) {
    Figure f;
    document(kLean, R"("in":0.1,"out":0.1,"parts":[{"kind":"takes","replace":[{"clip":)" + hex(kWalkClip) + R"(,"with":)" + hex(kLimpClip) + R"(}]},{"kind":"pace","walk":0.5,"only_without_takes":true}])");
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    f.tick(30);
    JAGE_CHECK(near(an::pace_of(f.world, f.e).walk, 0.5f, 1e-4f));  // it stands: the clip that is replaced does not play
    f.walk(true);
    f.tick(60);
    JAGE_CHECK(near(an::pace_of(f.world, f.e).walk, 1, 1e-4f));
    float most = 0;
    for (int i = 0; i < 90; ++i) {
        f.tick();
        most = std::max(most, std::abs(f.angle(kLeftLeg)));
    }
    JAGE_CHECK(near(most, 10, 0.2f));  // the walk swings by 30
}

JAGE_TEST(movement, the_higher_rank_asks_for_its_takes_first_and_the_next_where_none_fits) {
    matching_rig::register_assets();
    const an::Skeleton rig = matching_rig::biped();
    using V = std::array<float, 2>;
    const auto loop = [&](const char* name, float x, float z) { return matching_rig::take(&rig, name, 1, true, [=](float) { return V{x, z}; }, [](float) { return 0.0f; }); };
    const std::vector<an::Clip> clips{loop("walk", 0, 2), loop("limp", 0, 1.5f), loop("drag", 0, 1), loop("left", 2, 0), loop("limp left", 1.5f, 0)};
    an::PoseDbDocument doc;
    doc.name = "takes";
    doc.horizons = matching_rig::kHorizons;
    doc.tags = {"ground", "limp", "drag"};
    std::vector<const an::Clip*> all;
    for (std::size_t i = 0; i < clips.size(); ++i) {
        all.push_back(&clips[i]);
        doc.clips.push_back({"0000000000000001", i == 1 || i == 4 ? 2u : i == 2 ? 4u : 1u, true, 0, 0, 0});
    }
    an::PoseDatabase db;
    std::vector<std::string> warnings;
    std::string error;
    JAGE_CHECK(an::build_pose_database(doc, rig, nullptr, all, db, warnings, error));
    an::register_pose_database(0x90, db);
    document(kLean, R"("rank":1,"in":0,"out":0,"parts":[{"kind":"takes","tags":["limp"]}])");
    document(kBow, R"("rank":2,"in":0,"out":0,"parts":[{"kind":"takes","tags":["drag"]}])");
    ecs::World world;
    const ecs::Entity e = world.create<sc::Transform, an::Animator, an::MotionMatcher>();
    auto& start = *world.get<an::MotionMatcher>(e);
    start.database.id = 0x90;
    start.tag_mask = 1;
    const auto plays = [&](float x, float z) {
        auto& m = *world.get<an::MotionMatcher>(e);
        m.trajectory.clear();
        for (const float t : matching_rig::kHorizons) m.trajectory.push_back({t, {x * t, z * t}, 0});
        for (int i = 0; i < 30; ++i) {
            an::tick_world(world, kTick);
            an::tick_modifiers(world, kTick);
        }
        return world.get_read<an::MotionMatchState>(e)->clip_index;
    };
    JAGE_CHECK(plays(0, 2) == 0);
    JAGE_CHECK(an::put_modifier(world, e, kLean));
    JAGE_CHECK(plays(0, 2) == 1);
    JAGE_CHECK(an::put_modifier(world, e, kBow));
    JAGE_CHECK(plays(0, 2) == 2);
    JAGE_CHECK(plays(2, 0) == 4);   // nothing drags sideways: the limp asks
    JAGE_CHECK(plays(-2, 0) == 0 || plays(-2, 0) == 3);  // no take of either goes there: the usual ones
    JAGE_CHECK(an::take_modifier(world, e, kBow) && plays(0, 2) == 1);
    JAGE_CHECK(an::take_modifier(world, e, kLean) && plays(0, 2) == 0);
    // Bug: a modifier that went out lost its tags for a tick and got them back, and the matcher cut limp, walk, limp, walk.
    document(kLean, R"("rank":1,"in":0,"out":0.5,"parts":[{"kind":"takes","tags":["limp"]}])");
    JAGE_CHECK(an::put_modifier(world, e, kLean) && plays(0, 2) == 1 && an::take_modifier(world, e, kLean));
    int changes = 0;
    std::int32_t last = 1;
    for (int i = 0; i < 60; ++i) {
        an::tick_world(world, kTick);
        an::tick_modifiers(world, kTick);
        const std::int32_t now = world.get_read<an::MotionMatchState>(e)->clip_index;
        changes += now != last ? 1 : 0;
        last = now;
    }
    std::printf("    on its way out the take changes %d times\n", changes);
    JAGE_CHECK(changes == 1 && last == 0);
}

JAGE_TEST(movement, a_layer_shows_on_the_parts_of_the_body_it_names) {
    for (const auto& [body, spine] : {std::pair<std::string, float>{"spine", 60.0f}, {"left_leg", 0.0f}}) {
        Figure f(R"(,"parts":[{"kind":"layer","clip":)" + hex(kLeanClip) + R"(,"body":[")" + body + "\"]}]");
        f.walk(true);
        f.tick(30);
        JAGE_CHECK(near(f.angle(kSpine), spine, 0.1f));
    }
}

JAGE_TEST(movement, a_state_of_the_graph_carries_parts_by_its_weight) {
    Figure f(R"(,"parts":[{"kind":"pace","walk":0.5},)" + layer(kLeanClip) + "]");
    f.tick(5);
    JAGE_CHECK(an::pace_of(f.world, f.e).walk == 1);
    f.walk(true);
    f.tick(8);
    const float half = an::pace_of(f.world, f.e).walk;
    JAGE_CHECK(half > 0.55f && half < 0.95f);
    f.tick(20);
    JAGE_CHECK(near(an::pace_of(f.world, f.e).walk, 0.5f, 1e-4f) && near(f.angle(kSpine), 60, 0.1f));
    f.walk(false);
    f.tick(30);
    JAGE_CHECK(an::pace_of(f.world, f.e).walk == 1 && near(f.angle(kSpine), 0, 0.01f));
    // written back as it was read, and a state without parts names none
    const auto def = an::definition_of(f.world, f.e, nullptr);
    const std::string text = js::write(an::graph_to_json(def->graph));
    JAGE_CHECK(text.find("\"parts\"") != std::string::npos && text.find("\"parts\"") == text.rfind("\"parts\""));
}

JAGE_TEST(movement, a_part_that_is_off_does_nothing_and_stays_in_its_list) {
    const std::string parts = R"({"kind":"pace","walk":0.5,"enabled":false},)" + layer(kLeanClip, R"(,"enabled":false)") + R"(,{"kind":"signal","event":"breath","at":"foot_down","enabled":false})"
        R"(,{"kind":"signal","event":"breath","enabled":false},{"kind":"signal","event":"breath","at":"end","enabled":false})";
    Figure f(R"(,"parts":[)" + parts + "]");
    document(kBow, R"("in":0,"parts":[)" + parts + "]");
    int breaths = 0;
    const auto go = [&](bool walk) {
        f.walk(walk);
        for (int i = 0; i < 30; ++i) { f.tick(); breaths += f.events("breath"); }
    };
    go(true);
    JAGE_CHECK(an::put_modifier(f.world, f.e, kBow));
    go(true);
    JAGE_CHECK(an::pace_of(f.world, f.e).walk == 1 && near(f.angle(kSpine), 0, 0.01f));
    go(false);
    JAGE_CHECK(breaths == 0);
    const an::MoveModifier m = modifier("\"parts\":[" + parts + "]");
    JAGE_CHECK(js::write(an::parts_to_json(m.parts)) == js::write(parsed("[" + parts + "]")));
    const js::Value all = an::part_fields_json(m.parts[0]);
    JAGE_CHECK(all.find("walk") != nullptr && all.find("run") != nullptr && all.find("not_possible") != nullptr && all.find("enabled") == nullptr);
}

JAGE_TEST(movement, a_state_signals_once_as_it_is_entered_and_once_as_it_is_left) {
    Figure f(R"(,"parts":[{"kind":"signal","event":"on"},{"kind":"signal","event":"off","at":"end"}])");
    int on = 0, off = 0;
    float least = 1;
    const auto go = [&](int ticks) {
        for (int i = 0; i < ticks; ++i) {
            f.tick();
            on += f.events("on");
            off += f.events("off");
            for (const an::AnimationEventRecord& r : f.world.get_read<an::AnimationEvents>(f.e)->events) least = std::min(least, r.weight);
        }
    };
    go(10);
    JAGE_CHECK(on == 0 && off == 0);
    f.walk(true);
    go(60);
    JAGE_CHECK(on == 1 && off == 0);
    f.walk(false);
    go(60);
    JAGE_CHECK(on == 1 && off == 1);
    f.walk(true);
    go(60);
    std::printf("    entered twice, left once: %d and %d signals of weight %.2f at least\n", on, off, static_cast<double>(least));
    JAGE_CHECK(on == 2 && off == 1 && least == 1);
}

JAGE_TEST(movement, a_state_the_figure_begins_in_or_finds_in_another_graph_gives_no_start) {
    const std::string signals = R"(,"parts":[{"kind":"signal","event":"on"},{"kind":"signal","event":"off","at":"end"}])";
    Figure f;
    const auto graph = [&](std::uint64_t id, const char* first, const char* second) {
        an::Graph g;
        std::vector<std::string> issues;
        JAGE_CHECK(an::graph_from_json(parsed(R"({"format":"jage-anim-graph","name":"g","parameters":[{"name":"walks","type":"bool"}],"motions":[{"name":"walk","clip":)" + hex(kWalkClip) + R"(}],"layers":[{"name":"Base","machine":{"name":"Base","default":")" + first + R"(","states":[
            {"name":")" + first + R"(","motion":0)" + signals + R"(,"transitions":[{"destination":")" + second + R"(","conditions":[{"mode":"If","parameter":"walks"}],"duration":0.1}]},{"name":")" + second + R"(","motion":0)" + signals + "}]}}]}"), g, issues) && issues.empty());
        an::register_graph(id, g);
    };
    graph(0x71, "Rest", "Go");
    graph(0x72, "Sit", "Rise");
    int on = 0, off = 0;
    const auto go = [&](int ticks) { for (int i = 0; i < ticks; ++i) { f.tick(); on += f.events("on"), off += f.events("off"); } };
    f.world.get<an::Animator>(f.e)->graph.id = 0x71;
    go(20);
    JAGE_CHECK(on == 0 && off == 0);
    f.walk(true);
    go(20);
    JAGE_CHECK(on == 1 && off == 1);
    f.world.get<an::Animator>(f.e)->graph.id = 0x72;
    go(1);
    f.walk(false);
    go(20);
    std::printf("    one turn and another graph: %d and %d signals\n", on, off);
    JAGE_CHECK(on == 1 && off == 2);  // the state of the graph that went ends too
}

// Bug: put on again by another reaction, one kept the floor of its first time, and its way was off by that floor's turn; a floor that tipped over turned it round.
JAGE_TEST(movement, a_way_is_kept_against_the_floor_it_was_given_on) {
    constexpr std::uint64_t kFirst = 0x91, kThen = 0x92;
    static ecs::Entity deck;
    Figure f;
    deck = f.world.create<sc::Transform>();
    const auto lies = [&](float yaw, float tips) {
        const an::Quat r = an::qmul(an::qaxis_angle({0, 1, 0}, yaw * 0.0174532925f), an::qaxis_angle({1, 0, 0}, tips * 0.0174532925f));
        f.world.get<sc::Transform>(deck)->rotation = r;
        f.world.get<sc::LocalToWorld>(deck)->value = sc::Mat4::rotation(r);
    };
    an::set_floor_of([](const ecs::World&, ecs::Entity) { return deck; });
    document(kThen, R"("in":0,"hold":"parts","out":0,"parts":[{"kind":"stagger","way":1,"seconds":1}])");
    document(kFirst, R"("in":0,"hold":"parts","out":0,"parts":[{"kind":"flinch","seconds":0.1,"trunk":10},{"kind":"after","modifier":"0000000000000092"}])");
    const auto way = [&] { const an::Vec3 v = an::pace_of(f.world, f.e).push; return std::atan2(v.x, v.z) * 57.29578f; };
    const auto go = [&](int ticks) { for (int i = 0; i < ticks; ++i) f.tick(); };
    lies(90, 0);
    JAGE_CHECK(an::react(f.world, f.e, kThen, {0, 0, 1}));
    go(5);
    const float given = way();
    JAGE_CHECK(an::react(f.world, f.e, kFirst, {1, 0, 0}));
    go(10);
    const float again = way();
    lies(120, 0);
    go(1);
    const float with_it = way();
    float most = 0;
    for (int i = 1; i <= 30; ++i) {
        lies(120, static_cast<float>(i) * 4);
        go(1);
        most = std::max(most, std::abs(std::remainder(way() - with_it, 360.0f)));
    }
    an::set_floor_of(nullptr);
    std::printf("    given at %.1f degrees, again at %.1f, %.1f as the deck turned by 30; it moves by %.1f as the deck tips over\n", static_cast<double>(given), static_cast<double>(again), static_cast<double>(with_it), static_cast<double>(most));
    JAGE_CHECK(std::abs(given) < 0.1f && std::abs(again - 90) < 0.1f && std::abs(with_it - 120) < 0.1f && most < 0.1f);
}

// Bug: what a figure told hung on a memory beside its components: after a load a start or an end was missing, after a world was put back it came again.
JAGE_TEST(movement, a_world_loaded_or_put_back_at_any_tick_goes_on_as_it_did) {
    constexpr std::uint64_t kOne = 0x81, kOther = 0x82, kBlast = 0x83, kDazed = 0x84;
    constexpr std::size_t kTicks = 320;
    Figure f;
    turning_graph(kOne, "0.15", "");
    turning_graph(kOther, "0", " else");
    document(kLean, std::string(R"("in":0,"out":0.1,"hold":0.5,"parts":[)") + kSignals + R"(,{"kind":"pace","walk":0.5}])");
    document(kBow, R"("in":0,"out":0,"parts":[{"kind":"signal","event":"on","while":"moving"},{"kind":"signal","event":"off","at":"end","while":"moving"}])");
    document(kThird, std::string(R"("in":0.1,"out":0.1,"hold":{"steps":3},"parts":[)") + kSignals + "," + layer(kBowClip) + "]");
    document(kDazed, R"("in":0.05,"out":0.05,"hold":0.2,"parts":[{"kind":"pace","walk":0.5}])");
    document(kBlast, R"("rank":9,"in":0,"hold":"parts","out":0.05,"parts":[{"kind":"flinch","seconds":0.2,"trunk":10},{"kind":"stagger","way":[0,1],"seconds":0.2,"back":0.1},{"kind":"after","modifier":"0000000000000084"}])");
    f.world.get<an::Animator>(f.e)->graph.id = kOne;
    struct Act { std::size_t at; void (*what)(ecs::World& w, ecs::Entity e); };
    const Act acts[] = {
        {5, [](ecs::World& w, ecs::Entity e) { (void)an::put_modifier(w, e, kLean); }},
        {10, [](ecs::World& w, ecs::Entity e) { (void)an::put_modifier(w, e, kBow); }},
        {20, [](ecs::World& w, ecs::Entity e) { turn(w, e, Walks, true); }},
        {60, [](ecs::World& w, ecs::Entity e) { (void)an::take_modifier(w, e, kBow); }},
        {70, [](ecs::World& w, ecs::Entity e) { (void)an::put_modifier(w, e, kBow); }},
        {90, [](ecs::World& w, ecs::Entity e) { turn(w, e, Again, true); }},
        {93, [](ecs::World& w, ecs::Entity e) { turn(w, e, AtOnce, true); }},
        {100, [](ecs::World& w, ecs::Entity e) { turn(w, e, Walks, false); }},
        {103, [](ecs::World& w, ecs::Entity e) { turn(w, e, Walks, true); }},
        {130, [](ecs::World& w, ecs::Entity e) { w.get<an::AnimatorState>(e)->layers[1].weight = 0; }},
        {135, [](ecs::World& w, ecs::Entity e) { w.get<an::AnimatorState>(e)->layers[1].weight = 1; }},
        {150, [](ecs::World& w, ecs::Entity e) { w.get<an::Animator>(e)->enabled = false; }},
        {165, [](ecs::World& w, ecs::Entity e) { w.get<an::Animator>(e)->enabled = true; }},
        {180, [](ecs::World& w, ecs::Entity e) { w.get<an::Animator>(e)->graph.id = kOther; }},
        {185, [](ecs::World& w, ecs::Entity e) { turn(w, e, Walks, true); }},
        {195, [](ecs::World& w, ecs::Entity e) { turn(w, e, Walks, false); }},
        {200, [](ecs::World& w, ecs::Entity e) { w.get<an::Animator>(e)->fire_events = false; }},
        {205, [](ecs::World& w, ecs::Entity e) { (void)an::take_modifier(w, e, kBow); }},
        {210, [](ecs::World& w, ecs::Entity e) { w.get<an::Animator>(e)->fire_events = true; }},
        {215, [](ecs::World& w, ecs::Entity e) { turn(w, e, Walks, true); (void)an::put_modifier(w, e, kThird); }},
        {240, [](ecs::World& w, ecs::Entity e) { w.get<an::Animator>(e)->enabled = false; }},
        {245, [](ecs::World& w, ecs::Entity e) { w.get<an::Animator>(e)->graph.id = kOne; }},
        {250, [](ecs::World& w, ecs::Entity e) { w.get<an::Animator>(e)->enabled = true; (void)an::put_modifier(w, e, kBow); }},
        {255, [](ecs::World& w, ecs::Entity e) { turn(w, e, Walks, true); }},
        {258, [](ecs::World& w, ecs::Entity e) { JAGE_CHECK(an::react(w, e, kBlast, {1, 0, 0}, {.strength = 0.7f})); }},
        {290, [](ecs::World& w, ecs::Entity e) { w.remove(e, ecs::type_id<an::Animator>()); }},
    };
    const auto act = [&](ecs::World& w, std::size_t t) { for (const Act& a : acts) if (a.at == t) a.what(w, f.e); };
    std::vector<std::shared_ptr<const ecs::Snapshot>> saved;
    std::vector<Tale> tales;
    std::string error;
    int starts = 0, ends = 0;
    for (std::size_t t = 0; t < kTicks; ++t) {
        act(f.world, t);
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(ecs::capture(f.world, bytes, error));
        saved.push_back(ecs::Snapshot::open(std::move(bytes), error));
        tales.push_back(tale_of_a_tick(f.world, f.e));
        starts += f.events("on") + f.events("raised");
        ends += f.events("off") + f.events("lowered");
    }
    // the ticks after the one it starts from, against those of the first run
    int others = 0;
    const auto follow = [&](ecs::World& w, std::size_t from, const char* how) {
        JAGE_CHECK(ecs::restore(w, *saved[from], error));
        for (std::size_t t = from; t < std::min(from + 3, kTicks); ++t) {
            if (t > from) act(w, t);
            const Tale tale = tale_of_a_tick(w, f.e);
            if (tale == tales[t]) continue;
            if (others++ < 4) std::printf("    %s at tick %zu, tick %zu: told %s, the first time %s\n", how, from, t, tale.told.c_str(), tales[t].told.c_str());
        }
    };
    for (std::size_t from = 0; from < kTicks; ++from) {
        ecs::World loaded;
        follow(loaded, from, "loaded");
        an::forget_world(loaded);
    }
    for (std::size_t from = kTicks; from-- > 0;) follow(f.world, from, "put back");
    for (std::size_t k = 0; k < kTicks; ++k) follow(f.world, k * 37 % kTicks, "put back anywhere");
    std::printf("    %d starts and %d ends in the first run, %d ticks went another way\n", starts, ends, others);
    JAGE_CHECK(starts >= 10 && ends >= 10 && others == 0);
}

// Bug: a state entered again from itself gave neither an end nor a start, and one left for a state without parts lost its end.
JAGE_TEST(movement, every_stay_in_a_state_has_a_start_and_an_end_of_its_own) {
    struct Way { const char* name; const char* seconds; int stays; void (*go)(Figure& f); };
    const Way ways[] = {
        {"in and out", "0.15", 1, [](Figure&) {}},
        {"in and out at once", "0", 1, [](Figure&) {}},
        {"again from itself", "0.15", 2, [](Figure& f) { turn(f.world, f.e, Again, true); f.tick(20); }},
        {"again at once", "0.15", 2, [](Figure& f) { turn(f.world, f.e, AtOnce, true); f.tick(20); }},
        {"again, and again before it is there", "0.15", 3, [](Figure& f) { turn(f.world, f.e, Again, true); f.tick(3); turn(f.world, f.e, AtOnce, true); f.tick(20); }},
        {"in, out and in again", "0.15", 2, [](Figure& f) { turn(f.world, f.e, Walks, false); f.tick(20); turn(f.world, f.e, Walks, true); f.tick(20); }},
    };
    static int on, off;
    for (const Way& way : ways) {
        Figure f;
        turning_graph(0x81, way.seconds, "");
        f.world.get<an::Animator>(f.e)->graph.id = 0x81;
        f.tick(5);
        on = off = 0;
        f.heard = [](Figure& g) { on += g.events("on"), off += g.events("off"); };
        turn(f.world, f.e, Walks, true);
        f.tick(20);
        way.go(f);
        turn(f.world, f.e, Walks, false);
        f.tick(20);
        if (on != way.stays || off != way.stays) std::printf("    %s: %d starts and %d ends\n", way.name, on, off);
        JAGE_CHECK(on == way.stays && off == way.stays);
    }
    // cut before it is in: it was entered all the same
    Figure f;
    turning_graph(0x81, "0.15", "");
    f.world.get<an::Animator>(f.e)->graph.id = 0x81;
    f.tick(5);
    on = off = 0;
    f.heard = [](Figure& g) { on += g.events("on"), off += g.events("off"); };
    turn(f.world, f.e, Walks, true);
    f.tick(3);
    turn(f.world, f.e, Walks, false);
    f.tick(20);
    JAGE_CHECK(on == 1 && off == 1);
    // the layer's weight takes its parts away and brings them back, each with a weight that is heard
    f.heard = nullptr;
    const auto weighs = [&](const char* name) {
        for (const an::AnimationEventRecord& r : f.world.get_read<an::AnimationEvents>(f.e)->events) if (schema::intern_text(r.name) == name) return r.weight;
        return 0.0f;
    };
    f.world.get<an::AnimatorState>(f.e)->layers[1].weight = 0;
    f.tick();
    JAGE_CHECK(weighs("lowered") == 1 && weighs("raised") == 0);
    f.world.get<an::AnimatorState>(f.e)->layers[1].weight = 0.5f;
    f.tick();
    JAGE_CHECK(weighs("raised") == 0.5f && weighs("lowered") == 0);
}

// Bug: with an animator that was off its parts went on working unheard, and the clips' last events stood in the list for as long.
JAGE_TEST(movement, an_animator_that_goes_off_ends_its_parts_and_nothing_else) {
    Figure f(std::string(R"(,"parts":[)") + kSignals + "]");
    an::register_clip(kWalkClip, turned("walk", "LeftUpperLeg", 30, 1, true, 0.1f, 0.6f, 60));
    document(kLean, std::string(R"("in":0,"out":0,"parts":[)") + kSignals + R"(,{"kind":"pace","walk":0.5}])");
    document(kBow, R"("in":0,"out":0,"hold":0.5,"parts":[{"kind":"pace","run":0.5}])");
    f.walk(true);
    f.tick(60);
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean) && an::put_modifier(f.world, f.e, kBow));
    f.tick(10);
    const auto stamp = [&] { return f.world.get_read<an::AnimationEvents>(f.e)->tick; };
    const std::uint32_t before = stamp();
    JAGE_CHECK(f.events("clap") == 1 && an::pace_of(f.world, f.e).walk == 0.5f && an::pace_of(f.world, f.e).run == 0.5f);
    f.world.get<an::Animator>(f.e)->enabled = false;
    f.tick();
    const std::uint32_t gone = stamp();
    std::printf("    off: %d claps, %d ends in tick %u after tick %u\n", f.events("clap"), f.events("off"), gone, before);
    JAGE_CHECK(f.events("clap") == 0 && f.events("off") == 2 && f.events("on") == 0 && gone != before);
    for (const an::AnimationEventRecord& r : f.world.get_read<an::AnimationEvents>(f.e)->events) JAGE_CHECK(r.kind == an::AnimationEventKind::End && r.weight == 1);
    for (int i = 0; i < 40; ++i) {
        f.tick();
        JAGE_CHECK(f.world.get_read<an::AnimationEvents>(f.e)->events.empty());
    }
    // the pace stays and the clocks went on
    JAGE_CHECK(an::pace_of(f.world, f.e).walk == 0.5f && an::pace_of(f.world, f.e).run == 1);
    f.world.get<an::Animator>(f.e)->enabled = true;
    f.tick();
    JAGE_CHECK(f.events("on") == 2 && f.events("off") == 0 && stamp() != gone && stamp() != before);
}

// Bug: the feet counted as lifted while the animator was off, so a figure that stood made a step with each foot as it came on again.
JAGE_TEST(movement, a_figure_that_stands_makes_no_step_as_its_animator_comes_on_again) {
    for (const bool put_while_off : {false, true}) {
        Figure f;
        an::Clip stand = turned("stand", "Head", 0, 1, false);
        stand.settings.loop = false;
        an::register_clip(kStandClip, stand);
        JAGE_CHECK(f.world.add(f.e, ecs::type_id<an::FootLock>()));
        an::FootLock& lock = *f.world.get<an::FootLock>(f.e);
        lock.source = an::FootContactSource::Curves;
        lock.left_contact = lock.right_contact = 1;
        document(kLean, R"("in":0,"out":0,"hold":{"steps":3},"parts":[{"kind":"signal","event":"left","at":"left_foot_down"},{"kind":"signal","event":"right","at":"right_foot_down"}])");
        f.tick(10);
        f.world.get<an::Animator>(f.e)->enabled = !put_while_off;
        f.tick();
        JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
        f.tick(10);
        int falls = 0;
        for (int i = 0; i < 3; ++i) {
            f.world.get<an::Animator>(f.e)->enabled = false;
            f.tick(1 + i);
            f.world.get<an::Animator>(f.e)->enabled = true;
            f.tick();
            falls += f.events("left") + f.events("right");
        }
        std::printf("    %s: %d foot falls, %u steps counted\n", put_while_off ? "put on while off" : "off and on three times", falls, f.moves().active.empty() ? 99u : f.moves().active[0].steps);
        JAGE_CHECK(falls == 0 && f.moves().active.size() == 1 && f.moves().active[0].steps == 0);
    }
}

// Bug: a loop without marks counted as a pair of steps also under a figure that stood, so an idle clip set a foot down every time it went round.
JAGE_TEST(movement, a_figure_that_stands_in_a_loop_without_marks_makes_no_step) {
    Figure f;
    an::register_clip(kWalkClip, turned("walk", "LeftUpperLeg", 30, 1, true));
    document(kLean, R"("in":0,"out":0,"parts":[{"kind":"signal","event":"left","at":"left_foot_down"},{"kind":"signal","event":"right","at":"right_foot_down"}])");
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    std::array<int, 2> falls{};
    for (int i = 0; i < 360; ++i) {
        if (i == 180) f.walk(true);
        f.tick();
        falls[i < 180 ? 0 : 1] += f.events("left") + f.events("right");
    }
    std::printf("    %d foot falls in three seconds of standing, %d in three of walking\n", falls[0], falls[1]);
    JAGE_CHECK(falls[0] == 0 && falls[1] >= 5 && falls[1] <= 6);
}

// Bug: the tick in which the parts of an animator that is off end counted only where the figure fires events, which is each machine's own choice.
JAGE_TEST(movement, the_tick_an_animator_goes_off_in_counts_without_events_too) {
    Figure f;
    document(kLean, std::string(R"("in":0,"out":0,"parts":[)") + kSignals + "]");
    const ecs::Entity quiet = f.world.create<sc::Transform, an::Animator, an::CapsuleMotion>();
    *f.world.get<an::Animator>(quiet) = *f.world.get_read<an::Animator>(f.e);
    f.world.get<an::Animator>(quiet)->fire_events = false;
    f.tick(5);
    for (const ecs::Entity e : {f.e, quiet}) JAGE_CHECK(an::put_modifier(f.world, e, kLean));
    f.tick(5);
    const auto ticks = [&](ecs::Entity e) { return f.world.get_read<an::AnimatorState>(e)->tick; };
    const std::uint32_t before = ticks(f.e);
    JAGE_CHECK(ticks(quiet) == before);
    for (const ecs::Entity e : {f.e, quiet}) f.world.get<an::Animator>(e)->enabled = false;
    f.tick(3);
    std::printf("    off for three ticks: tick %u after %u, %u without events\n", ticks(f.e), before, ticks(quiet));
    JAGE_CHECK(f.events("off") == 0 && ticks(f.e) == before + 1 && ticks(quiet) == before + 1);
}

// A game that wants no events on one machine: what works stays the same there, and a start told before has no end.
JAGE_TEST(movement, a_figure_that_fires_no_events_keeps_the_same_modifiers) {
    Figure f;
    document(kLean, std::string(R"("in":0,"out":0.1,"parts":[)") + kSignals + "]");
    const ecs::Entity quiet = f.world.create<sc::Transform, an::Animator, an::CapsuleMotion>();
    *f.world.get<an::Animator>(quiet) = *f.world.get_read<an::Animator>(f.e);
    int differ = 0;
    std::array<std::array<int, 2>, 2> heard{};
    for (int i = 0; i < 80; ++i) {
        if (i == 10) for (const ecs::Entity e : {f.e, quiet}) JAGE_CHECK(an::put_modifier(f.world, e, kLean));
        if (i == 20) f.world.get<an::Animator>(quiet)->fire_events = false;
        if (i == 30) for (const ecs::Entity e : {f.e, quiet}) JAGE_CHECK(an::take_modifier(f.world, e, kLean));
        if (i == 60) f.world.get<an::Animator>(quiet)->fire_events = true;
        f.tick();
        if (i >= 10) differ += moves_text(f.world, quiet) != moves_text(f) ? 1 : 0;
        for (std::size_t who = 0; who < 2; ++who) for (const an::AnimationEventRecord& r : f.world.get_read<an::AnimationEvents>(who == 0 ? f.e : quiet)->events) ++heard[who][r.kind == an::AnimationEventKind::Start ? 0 : 1];
    }
    JAGE_CHECK(differ == 0 && heard[0] == (std::array<int, 2>{1, 1}) && heard[1] == (std::array<int, 2>{1, 0}));
}

// Bug: a part that works while the figure moves gave its signal with the first hundredths of its weight.
JAGE_TEST(movement, a_start_has_the_weight_of_its_part_once_it_is_in) {
    Figure f;
    document(kLean, R"("in":0.5,"out":0.5,"parts":[{"kind":"signal","event":"on","while":"moving"},{"kind":"signal","event":"off","at":"end","while":"moving"},{"kind":"signal","event":"half","from":0.5}])");
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean, {.strength = 0.6f}));
    std::vector<float> weights;
    for (int i = 0; i < 120; ++i) {
        if (i == 20) f.walk(true);
        if (i == 60) f.walk(false);
        f.tick();
        for (const an::AnimationEventRecord& r : f.world.get_read<an::AnimationEvents>(f.e)->events) weights.push_back(r.weight);
    }
    for (const float w : weights) std::printf("    %.3f\n", static_cast<double>(w));
    JAGE_CHECK(weights.size() == 3 && std::ranges::all_of(weights, [](float w) { return w == 1; }));
}

// Bug: a list of parts built in code was not cut at the most a figure keeps.
JAGE_TEST(movement, parts_beyond_the_most_are_left_out_of_a_list_built_in_code_too) {
    Figure f(std::string(R"(,"parts":[)") + kSignals + "]");
    an::MoveModifier m = modifier(R"("in":0,"parts":[{"kind":"signal","event":"many"}])");
    m.parts.resize(an::kMostParts + 8, m.parts.front());
    an::register_modifier(kLean, m);
    an::Graph g = an::definition_of(f.world, f.e, nullptr)->graph;
    for (an::State& state : g.layers[0].states) if (state.name == "Walk") state.parts.resize(an::kMostParts + 1, state.parts.front());
    an::register_graph(0x81, g);
    f.world.get<an::Animator>(f.e)->graph.id = 0x81;
    f.tick();
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    f.tick();
    JAGE_CHECK(f.events("many") == static_cast<int>(an::kMostParts) && an::modifier_asset(kLean)->parts.size() == an::kMostParts);
    f.walk(true);
    f.tick();
    JAGE_CHECK(f.events("on") == static_cast<int>(an::kMostParts) - 1);
}

// Bug: on a machine that only watches a figure no signal of a beginning or an end came.
JAGE_TEST(movement, a_figure_whose_state_comes_from_elsewhere_gives_each_signal_once) {
    // its state comes every third tick, or comes again until there is a newer one
    for (const bool again : {false, true}) {
        Figure f(R"(,"parts":[{"kind":"signal","event":"on"},{"kind":"signal","event":"off","at":"end"}])");
        const auto both = [](const char* rest) { return std::string(rest) + R"(,"parts":[{"kind":"signal","event":"on"},{"kind":"signal","event":"off","at":"end"}])"; };
        document(kLean, both(R"("in":0.2,"out":0.3)"));
        document(kBow, both(R"("in":0,"out":0)"));
        const ecs::Entity seen = f.world.create<sc::Transform, an::Animator, an::CapsuleMotion, an::MoveModifiers>();
        *f.world.get<an::Animator>(seen) = *f.world.get_read<an::Animator>(f.e);
        f.tick(2);
        std::array<std::array<int, 2>, 2> heard{};
        int ticks = 0;
        std::uint64_t read = 0;
        an::AnimatorState state;
        an::MoveModifiers moves;
        const auto go = [&](int n) {
            for (int i = 0; i < n; ++i) {
                const bool fresh = ticks++ % 3 == 0;
                if (fresh) state = *f.world.get_read<an::AnimatorState>(f.e), moves = *f.world.get_read<an::MoveModifiers>(f.e);
                if (fresh || again) *f.world.get<an::AnimatorState>(seen) = state, *f.world.get<an::MoveModifiers>(seen) = moves;
                f.tick();
                for (const an::SignalShown& s : an::signals_shown(f.world, read)) {
                    ++heard[s.figure == f.e ? 0 : 1][s.begins ? 0 : 1];
                    read = s.number;
                }
            }
        };
        go(10);
        for (const std::uint64_t id : {kLean, kBow}) {
            JAGE_CHECK(an::put_modifier(f.world, f.e, id));
            go(31);
            JAGE_CHECK(an::take_modifier(f.world, f.e, id));
            go(31);
        }
        f.walk(true);
        go(31);
        f.walk(false);
        go(31);
        std::printf("    the figure gives %d and %d signals, its copy %d and %d\n", heard[0][0], heard[0][1], heard[1][0], heard[1][1]);
        JAGE_CHECK(heard[0] == (std::array<int, 2>{3, 3}) && heard[1] == heard[0]);
    }
}

namespace {
// Counts what a machine shows, as a reader does that comes once a frame.
struct Shown {
    std::uint64_t read = 0;
    int starts = 0, ends = 0;
    void look(const ecs::World& w) {
        for (const an::SignalShown& s : an::signals_shown(w, read)) {
            ++(s.begins ? starts : ends);
            read = s.number;
        }
    }
};
}  // namespace

// Bug: an end the server took back was followed by a second one without a start between them.
JAGE_TEST(movement, an_end_that_is_taken_back_begins_again) {
    Figure f;
    document(kLean, std::string(R"("in":0,"out":0,"parts":[)") + kSignals + "]");
    Shown shown;
    f.tick(5);
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    f.tick(60);
    shown.look(f.world);
    JAGE_CHECK(shown.starts == 1 && shown.ends == 0);
    const an::MoveModifiers before = f.moves();
    JAGE_CHECK(an::take_modifier(f.world, f.e, kLean));
    f.tick();
    shown.look(f.world);
    JAGE_CHECK(shown.starts == 1 && shown.ends == 1);
    *f.world.get<an::MoveModifiers>(f.e) = before;  // the server says it is still on
    f.tick(40);
    JAGE_CHECK(an::take_modifier(f.world, f.e, kLean));
    f.tick(5);
    shown.look(f.world);
    std::printf("    %d starts and %d ends\n", shown.starts, shown.ends);
    JAGE_CHECK(shown.starts == 2 && shown.ends == 2);
}

// A game that starts a sound that goes on with a start relies on the end.
JAGE_TEST(movement, every_start_a_machine_shows_has_its_end_whatever_becomes_of_the_figure) {
    struct Way { const char* name; int starts; void (*out)(Figure& f); };
    const Way ways[] = {
        {"it fires no events any more", 2, [](Figure& f) { f.world.get<an::Animator>(f.e)->fire_events = false; }},
        {"off and on again", 4, [](Figure& f) { f.world.get<an::Animator>(f.e)->fire_events = false; f.tick(5); f.world.get<an::Animator>(f.e)->fire_events = true; f.tick(5); f.world.get<an::Animator>(f.e)->enabled = false; }},
        {"its animator is off", 2, [](Figure& f) { f.world.get<an::Animator>(f.e)->enabled = false; }},
        {"its animator is gone", 2, [](Figure& f) { f.world.remove(f.e, ecs::type_id<an::Animator>()); }},
        {"its modifiers are gone", 2, [](Figure& f) { f.world.remove(f.e, ecs::type_id<an::MoveModifiers>()); f.world.get<an::Animator>(f.e)->fire_events = false; }},
        {"it is disabled", 2, [](Figure& f) { f.world.set_enabled(f.e, false); }},
        {"the last figure is gone", 2, [](Figure& f) { f.world.destroy(f.e); }},
        {"their files say something else", 2, [](Figure& f) { document(kLean, R"("in":0,"parts":[{"kind":"pace","walk":0.9}])"); f.walk(false); }},
    };
    for (const Way& way : ways) {
        Figure f(std::string(R"(,"parts":[)") + kSignals + "]");
        document(kLean, std::string(R"("in":0,"out":0,"parts":[)") + kSignals + "]");
        Shown shown;
        f.tick(5);
        f.walk(true);
        f.tick(5);
        JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
        f.tick(30);
        shown.look(f.world);
        JAGE_CHECK(shown.starts == 2 && shown.ends == 0);
        way.out(f);
        for (int i = 0; i < 30; ++i) {
            an::tick_world(f.world, kTick);
            an::tick_modifiers(f.world, kTick);
        }
        shown.look(f.world);
        if (shown.starts != way.starts || shown.ends != way.starts) std::printf("    %s: %d starts and %d ends\n", way.name, shown.starts, shown.ends);
        JAGE_CHECK(shown.starts == way.starts && shown.ends == way.starts);
    }
}

// A reader that comes twice in a tick, or after two of them, has each signal once; one that comes too late has none.
JAGE_TEST(movement, a_signal_is_there_for_a_second_and_has_a_number) {
    Figure f;
    document(kLean, std::string(R"("in":0,"out":0,"parts":[)") + kSignals + "]");
    f.tick(5);
    Shown shown;
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    f.tick(2);
    shown.look(f.world);
    shown.look(f.world);
    JAGE_CHECK(shown.starts == 1);
    f.tick(50);
    JAGE_CHECK(an::signals_shown(f.world).size() == 1 && an::signals_shown(f.world, shown.read).empty());
    f.tick(20);
    JAGE_CHECK(an::signals_shown(f.world).empty());
}

// Who joins late or loads a world is not told that what works already began now, and hears it end.
JAGE_TEST(movement, a_figure_seen_for_the_first_time_begins_nothing_but_what_begins_then) {
    for (const bool young : {false, true}) {
        Figure f;
        document(kLean, std::string(R"("in":0,"out":0,"parts":[)") + kSignals + "]");
        f.tick(5);
        if (!young) JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
        f.tick(5);
        std::vector<std::uint8_t> bytes;
        std::string error;
        JAGE_CHECK(ecs::capture(f.world, bytes, error));
        const auto saved = ecs::Snapshot::open(std::move(bytes), error);
        ecs::World loaded;
        JAGE_CHECK(ecs::restore(loaded, *saved, error));
        if (young) JAGE_CHECK(an::put_modifier(loaded, f.e, kLean));
        Shown shown;
        const auto go = [&] { for (int i = 0; i < 5; ++i) { an::tick_world(loaded, kTick); an::tick_modifiers(loaded, kTick); } shown.look(loaded); };
        go();
        JAGE_CHECK(shown.starts == (young ? 1 : 0) && shown.ends == 0);
        JAGE_CHECK(an::take_modifier(loaded, f.e, kLean));
        go();
        JAGE_CHECK(shown.starts == (young ? 1 : 0) && shown.ends == 1);
        an::forget_world(loaded);
    }
}

// Bug: a modifier set to nothing and then taken off gave no end.
JAGE_TEST(movement, every_signal_at_the_start_has_its_one_at_the_end_whatever_the_way_out) {
    const std::string both = R"("parts":[{"kind":"signal","event":"on"},{"kind":"signal","event":"off","at":"end"}])", with = "," + both;
    struct Way { const char* name; std::string rest; int starts; void (*out)(Figure& f); };
    const Way ways[] = {
        {"taken off", R"("in":0.1,"out":0.2)", 1, [](Figure& f) { (void)an::take_modifier(f.world, f.e, kLean); }},
        {"taken off at once", R"("in":0,"out":0)", 1, [](Figure& f) { (void)an::take_modifier(f.world, f.e, kLean); }},
        {"set to nothing", R"("in":0.1,"out":0.2)", 1, [](Figure& f) { (void)an::set_modifier_strength(f.world, f.e, kLean, 0); }},
        {"set to nothing, then taken off", R"("in":0.1,"out":0.2)", 1, [](Figure& f) { (void)an::set_modifier_strength(f.world, f.e, kLean, 0); f.tick(20); (void)an::take_modifier(f.world, f.e, kLean); }},
        {"its time is over", R"("in":0.1,"out":0.2,"hold":0.5)", 1, [](Figure&) {}},
        {"a stronger one of its group", R"("in":0.1,"out":0.2,"group":"wound")", 1, [](Figure& f) { (void)an::put_modifier(f.world, f.e, kBow); }},
        {"off and on again", R"("in":0.1,"out":0.2)", 2, [](Figure& f) {
            (void)an::take_modifier(f.world, f.e, kLean); f.tick(5); (void)an::put_modifier(f.world, f.e, kLean); f.tick(20); (void)an::take_modifier(f.world, f.e, kLean); }},
        {"off and on in one tick", R"("in":0.1,"out":0.2)", 1, [](Figure& f) {
            (void)an::take_modifier(f.world, f.e, kLean); (void)an::put_modifier(f.world, f.e, kLean); f.tick(20); (void)an::take_modifier(f.world, f.e, kLean); }},
        {"the same file read anew, then taken off", R"("in":0.1,"out":0.2)", 1, [](Figure& f) {
            document(kLean, std::string(R"("in":0.1,"out":0.2,"parts":[)") + kSignals + "]"); f.tick(20); (void)an::take_modifier(f.world, f.e, kLean); }},
        {"another file under its name", R"("in":0.1,"out":0.2)", 1, [](Figure&) { document(kLean, R"("in":0.1,"out":0.2,"parts":[{"kind":"pace","walk":0.9}])"); }},
    };
    static int on, off;
    for (const Way& way : ways) {
        Figure f;
        document(kBow, R"("rank":1,"in":0,"out":0,"group":"wound","parts":[{"kind":"pace","walk":0.9}])");
        document(kLean, way.rest + with);
        on = off = 0;
        const auto hear = [](Figure& g) { on += g.events("on"), off += g.events("off"); };
        f.heard = hear;
        f.tick(5);
        JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
        f.tick(20);
        const bool began = on == 1 && off == 0;
        way.out(f);
        f.tick(60);
        if (!began || on != way.starts || off != way.starts) std::printf("    %s: %d and %d signals\n", way.name, on, off);
        JAGE_CHECK(began && on == way.starts && off == way.starts);
    }
}

// Bug: the weight of its layer was counted twice.
JAGE_TEST(movement, a_state_on_an_upper_layer_works_by_the_layers_weight) {
    Figure f;
    for (const float weight : {0.5f, 0.6f}) {
        an::Graph g;
        std::vector<std::string> issues;
        JAGE_CHECK(an::graph_from_json(parsed(R"({"format":"jage-anim-graph","name":"g","motions":[{"name":"stand","clip":)" + hex(kStandClip) + R"(}],"layers":[{"name":"Base","machine":{"name":"Base","default":"Stand","states":[{"name":"Stand","motion":0}]}},
            {"name":"Arms","weight":)" + std::to_string(weight) + R"(,"machine":{"name":"Arms","default":"Tired","states":[{"name":"Tired","motion":0,"parts":[{"kind":"pace","walk":0.5,"not_possible":["jump"]}]}]}}]})"), g, issues) && issues.empty());
        const std::uint64_t id = weight > 0.55f ? 0x74 : 0x73;
        an::register_graph(id, g);
        f.world.get<an::Animator>(f.e)->graph.id = id;
        f.tick(3);
        const an::MovePace pace = an::pace_of(f.world, f.e);
        std::printf("    a layer of %.1f: walk %.3f\n", static_cast<double>(weight), static_cast<double>(pace.walk));
        JAGE_CHECK(near(pace.walk, 1 - 0.5f * weight, 1e-4f) && !pace.can(an::MoveAbility::Jump));
    }
}

JAGE_TEST(movement, a_graph_changed_while_it_plays_signals_no_state_that_was_neither_entered_nor_left) {
    Figure f(R"(,"parts":[{"kind":"signal","event":"on"},{"kind":"signal","event":"off","at":"end"}])");
    int on = 0, off = 0;
    const auto go = [&](int ticks) { for (int i = 0; i < ticks; ++i) { f.tick(); on += f.events("on"); off += f.events("off"); } };
    go(5);
    f.walk(true);
    go(40);
    JAGE_CHECK(on == 1 && off == 0);
    // a state before the others moves each of them one place on
    std::string text = js::write(an::graph_to_json(an::definition_of(f.world, f.e, nullptr)->graph));
    text.insert(text.find('[', text.find("\"states\"")) + 1, R"({"name":"First","motion":0},)");
    an::Graph changed;
    std::vector<std::string> issues;
    JAGE_CHECK(an::graph_from_json(parsed(text), changed, issues) && changed.layers[0].states.size() == 3);
    const std::vector<an::SignalShown> shown = an::signals_shown(f.world);
    const std::uint64_t heard = shown.empty() ? 0 : shown.back().number;
    an::change_graph(f.world, kGraph, changed);
    go(10);
    JAGE_CHECK(on == 1 && off == 0 && an::signals_shown(f.world, heard).empty());
    f.walk(false);
    go(40);
    JAGE_CHECK(on == 1 && off == 1);
}

namespace {
// The figure's graph with something changed, read from its text as an editor hands it over.
an::Graph edited(Figure& f, const std::function<void(an::Graph&)>& change) {
    an::Graph g = an::definition_of(f.world, f.e, nullptr)->graph, read;
    change(g);
    std::vector<std::string> issues;
    JAGE_CHECK(an::graph_from_json(an::graph_to_json(g), read, issues) && issues.empty());
    return read;
}
void edit_graph(Figure& f, const std::function<void(an::Graph&)>& change) { an::change_graph(f.world, kGraph, edited(f, change)); }
std::vector<an::MovePart> parts_of(const std::string& list) {
    std::vector<std::string> issues;
    std::vector<an::MovePart> parts = an::parts_from_json(parsed("[" + list + "]"), issues, true);
    JAGE_CHECK(issues.empty());
    return parts;
}
// Ticks a figure and counts what both lists tell of `on` and `off`.
struct Listener {
    Figure& f;
    int on = 0, off = 0, shown_on = 0, shown_off = 0;
    std::uint64_t heard = 0;
    void go(int ticks) {
        for (int i = 0; i < ticks; ++i) {
            f.tick();
            on += f.events("on");
            off += f.events("off");
            for (const an::SignalShown& s : an::signals_shown(f.world, heard)) {
                heard = s.number;
                (s.begins ? shown_on : shown_off) += 1;
            }
        }
    }
    [[nodiscard]] bool told(int starts, int ends) const {
        if (on != starts || shown_on != starts || off != ends || shown_off != ends) std::printf("    on %d and %d, off %d and %d\n", on, shown_on, off, shown_off);
        return on == starts && shown_on == starts && off == ends && shown_off == ends;
    }
};
}  // namespace

// Bug: an edit of the graph in a running game lost the starts and the ends that were due in the next tick, and the end of a part it took away.
JAGE_TEST(movement, an_edit_while_the_game_runs_loses_no_start_and_no_end) {
    const std::string parts = std::string(R"(,"parts":[)") + kSignals + "]";
    const auto slow = [](float walk) {  // the first of three parts, the signals stand behind it
        return [walk](an::Graph& g) { g.layers[0].states[1].parts = parts_of(R"({"kind":"pace","walk":)" + std::to_string(walk) + "}," + kSignals); };
    };
    {   // a slider is dragged while the state is entered and while it is left
        Figure f(parts);
        Listener l{f};
        l.go(3);
        for (int i = 0; i < 24; ++i) {
            if (i == 4 || i == 14) f.walk(i == 4);
            edit_graph(f, slow(0.5f + 0.01f * static_cast<float>(i)));
            l.go(1);
        }
        l.go(30);
        JAGE_CHECK(l.told(1, 1));
    }
    {   // the edit takes the parts away
        Figure f(parts);
        Listener l{f};
        l.go(3);
        f.walk(true);
        l.go(30);
        edit_graph(f, [](an::Graph& g) { g.layers[0].states[1].parts.clear(); });
        l.go(5);
        JAGE_CHECK(l.on == 1 && l.shown_on == 1 && l.shown_off == 1);
        // and brings them: they begin
        edit_graph(f, [](an::Graph& g) { g.layers[0].states[1].parts = parts_of(kSignals); });
        l.go(5);
        JAGE_CHECK(l.on == 2 && l.shown_on == 2 && l.shown_off == 1);
    }
    {   // an edit while the animator is off
        Figure f(parts);
        Listener l{f};
        l.go(3);
        f.walk(true);
        l.go(30);
        f.world.get<an::Animator>(f.e)->enabled = false;
        l.go(3);
        JAGE_CHECK(l.told(1, 1));
        edit_graph(f, slow(0.5f));
        f.world.get<an::Animator>(f.e)->enabled = true;
        l.go(3);
        JAGE_CHECK(l.told(2, 1));
    }
}

// Bug: a part turned off in a running game told no end, and turned on again it told a second start.
JAGE_TEST(movement, a_part_an_edit_moves_or_turns_off_and_on_starts_and_ends_once_each_time) {
    const std::string parts = std::string(R"(,"parts":[)") + kSignals + "]";
    const auto eyes = [](bool open) { return [open](an::Graph& g) { for (an::MovePart& p : g.layers[0].states[1].parts) p.enabled = open; }; };
    const auto swap = [](an::Graph& g) { std::swap(g.layers[0].states[1].parts[0], g.layers[0].states[1].parts[1]); };
    {
        Figure f(parts);
        Listener l{f};
        l.go(3);
        f.walk(true);
        l.go(30);
        edit_graph(f, swap);
        l.go(5);
        JAGE_CHECK(l.told(1, 0));
        edit_graph(f, eyes(false));
        l.go(5);
        JAGE_CHECK(l.told(1, 1));
        edit_graph(f, eyes(true));
        l.go(5);
        JAGE_CHECK(l.told(2, 1));
        // before the next tick nobody hears of it
        edit_graph(f, eyes(false));
        edit_graph(f, eyes(true));
        l.go(5);
        JAGE_CHECK(l.told(2, 1));
        f.walk(false);
        l.go(40);
        JAGE_CHECK(l.told(2, 2));
    }
    {   // of two alike the one that is off goes: the other is still the one that plays
        const std::string off = R"({"kind":"signal","event":"on","enabled":false},{"kind":"signal","event":"off","at":"end","enabled":false})";
        Figure f(R"(,"parts":[)" + off + "," + kSignals + "]");
        Listener l{f};
        l.go(3);
        f.walk(true);
        l.go(30);
        edit_graph(f, [](an::Graph& g) { std::vector<an::MovePart>& all = g.layers[0].states[1].parts; all.erase(all.begin(), all.begin() + 2); });
        l.go(5);
        JAGE_CHECK(l.told(1, 0));
        f.walk(false);
        l.go(40);
        JAGE_CHECK(l.told(1, 1));
    }
    {   // a figure in a graph that never had a part
        Figure f;
        Listener l{f};
        l.go(3);
        f.walk(true);
        l.go(30);
        JAGE_CHECK(!f.world.has<an::MoveModifiers>(f.e));
        const auto give = [](const std::string& list) { return [list](an::Graph& g) { g.layers[0].states[1].parts = parts_of(list); }; };
        const std::string pace = R"({"kind":"pace","walk":0.5})";
        edit_graph(f, give(kSignals));
        edit_graph(f, give(pace + "," + kSignals));
        l.go(5);
        JAGE_CHECK(l.told(1, 0) && near(an::pace_of(f.world, f.e).walk, 0.5f, 1e-4f));
        // the undo of both takes the parts away, the redo brings them again
        edit_graph(f, give(kSignals));
        edit_graph(f, give(""));
        l.go(5);
        JAGE_CHECK(l.on == 1 && l.shown_on == 1 && l.shown_off == 1);
        edit_graph(f, give(kSignals));
        l.go(5);
        JAGE_CHECK(l.on == 2 && l.shown_on == 2 && l.shown_off == 1);
    }
}

// Bug: takes that replaced no clip of the graph stayed without effect when an edit brought that clip.
JAGE_TEST(movement, takes_that_found_no_clip_work_once_an_edit_brings_it) {
    Figure f;
    document(kLean, R"("in":0,"parts":[{"kind":"takes","replace":[{"clip":)" + hex(kBowClip) + R"(,"with":)" + hex(kLeanClip) + "}]}]");
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    f.tick(5);
    JAGE_CHECK(near(f.angle(kSpine), 0, 0.1f));
    edit_graph(f, [](an::Graph& g) { g.motions[0].clip = hex(kBowClip).substr(1, 16); });
    f.tick(2);
    JAGE_CHECK(near(f.angle(kSpine), 60, 0.1f));
}

// Bug: a small graph that was edited while a part played it left the part's clock at the old numbers, past the end of the states.
JAGE_TEST(movement, a_part_goes_on_in_its_small_graph_when_that_is_edited_while_it_plays) {
    constexpr std::uint64_t kSmall = 0x75;
    const auto small = [](const std::string& states, const std::string& starts) {
        an::Graph g;
        std::vector<std::string> issues;
        JAGE_CHECK(an::graph_from_json(parsed(R"({"format":"jage-anim-graph","name":"small","motions":[{"name":"lean","clip":)" + hex(kLeanClip) + R"(},{"name":"bow","clip":)" + hex(kBowClip) + R"(}],"layers":[{"name":"Base","machine":{"name":"Base","default":")" + starts + R"(","states":[)" + states + "]}}]}"), g, issues) && issues.empty());
        return g;
    };
    const std::string lean = R"({"name":"Lean","motion":0})", bow = R"({"name":"Bow","motion":1})", part = R"({"kind":"layer","graph":)" + hex(kSmall) + "}";
    Figure f(R"(,"parts":[)" + part + "]");
    an::register_graph(kSmall, small(lean + "," + bow, "Bow"));
    document(kLean, R"("in":0,"out":0,"parts":[)" + part + "]");
    f.walk(true);
    f.tick(20);
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean));
    f.tick(20);
    std::vector<double> before;
    const auto at = [&](int state, bool goes_on) {  // one clock of the state's part and one of the modifier's
        std::vector<double> now;
        for (const an::ModifierLayer& c : f.moves().layers) if (c.layer == 1) {
            now.push_back(jage::core::normalized(c.state.time));
            JAGE_CHECK(c.state.state == state);
        }
        JAGE_CHECK(now.size() == 2);
        for (std::size_t i = 0; goes_on && i < std::min(now.size(), before.size()); ++i) JAGE_CHECK(std::abs(now[i] - before[i] - kTick) < 1e-6);
        before = now;
    };
    at(1, false);
    JAGE_CHECK(near(f.angle(kSpine), -40, 0.1f));
    an::change_graph(f.world, kSmall, small(bow, "Bow"));
    f.tick();
    at(0, true);
    JAGE_CHECK(near(f.angle(kSpine), -40, 0.1f));
    an::change_graph(f.world, kSmall, small(lean, "Lean"));
    an::present_world(f.world, 1, static_cast<float>(kTick));  // a game that stands shows it too
    JAGE_CHECK(near(f.angle(kSpine), 60, 0.1f));
    f.tick();
    at(0, false);
    for (const double time : before) JAGE_CHECK(time <= 2 * kTick);
    JAGE_CHECK(near(f.angle(kSpine), 60, 0.1f));
}

JAGE_TEST(movement, a_layer_turned_off_ends_what_its_state_began_and_begins_it_again) {
    Figure f;
    turning_graph(0x76, "0.25", "");
    f.world.get<an::Animator>(f.e)->graph.id = 0x76;
    std::uint64_t heard = 0;
    const auto count = [&](const char* name) {  // in both lists alike
        f.tick();
        int told = f.events(name), shown = 0;
        for (const an::SignalShown& s : an::signals_shown(f.world, heard)) {
            heard = s.number;
            shown += schema::intern_text(s.name) == name ? 1 : 0;
        }
        JAGE_CHECK(told == shown);
        return told;
    };
    f.tick(5);
    const auto arms = [&](bool on) { an::set_layer(*f.world.get<an::AnimatorState>(f.e), 1, on, 1); };
    arms(false);
    JAGE_CHECK(count("lowered") == 1 && count("lowered") == 0);
    arms(true);
    JAGE_CHECK(count("raised") == 1 && count("raised") == 0);
}

JAGE_TEST(movement, a_state_refuses_a_part_that_works_in_a_modifier_alone_and_says_where_it_belongs) {
    const std::string swap = R"({"kind":"takes","replace":[{"clip":)" + hex(kWalkClip) + R"(,"with":)" + hex(kLimpClip) + "}]}";
    const std::string graph = R"({"format":"jage-anim-graph","name":"g","motions":[{"name":"walk","clip":)" + hex(kWalkClip) + R"(}],"layers":[{"name":"Base","machine":{"name":"Base","default":"Walk","states":[{"name":"Walk","motion":0,"parts":[)" + swap + "]}]}}]}";
    an::Graph g;
    std::vector<std::string> issues;
    JAGE_CHECK(an::graph_from_json(parsed(graph), g, issues) && issues.size() == 1);
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(!issues.empty() && issues[0].find("part 1") != std::string::npos && issues[0].find(".movemod.json") != std::string::npos);
    // it stays in its file as it was
    const js::Value kept = an::graph_to_json(g);
    const js::Value* parts = kept.find("layers")->as_array()[0].find("machine")->find("states")->as_array()[0].find("parts");
    if (parts != nullptr) std::printf("    %s\n", js::write(*parts).c_str());
    JAGE_CHECK(parts != nullptr && parts->as_array().size() == 1 && js::write(parts->as_array()[0]) == js::write(parsed(swap)));
}

JAGE_TEST(movement, what_is_no_number_does_not_reach_a_figure) {
    Figure f;
    document(kLean, R"("in":0,"parts":[{"kind":"pace","walk":[1,0.5],"not_possible":[200]}])");
    constexpr float kNone = std::numeric_limits<float>::quiet_NaN();
    JAGE_CHECK(!an::put_modifier(f.world, f.e, kLean, {.strength = kNone}) && !an::put_modifier(f.world, f.e, kLean, {.direction = kNone}));
    f.tick();
    JAGE_CHECK(!f.world.has<an::MoveModifiers>(f.e));
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean, {.strength = 0.5f}));
    f.tick(5);
    const std::string before = moves_text(f);
    JAGE_CHECK(!an::put_modifier(f.world, f.e, kLean, {.strength = kNone}) && !an::put_modifier(f.world, f.e, kLean, {.direction = std::numeric_limits<float>::infinity()}) && moves_text(f) == before);
    // a number a file gives for an ability that is none, and one beyond every float
    JAGE_CHECK(near(an::pace_of(f.world, f.e).walk, 0.75f, 1e-4f) && an::pace_of(f.world, f.e).not_possible == 0);
    an::MovePart part;
    std::string error;
    JAGE_CHECK(!an::part_from_json(parsed(R"({"kind":"pace","walk":1e39})"), part, error) && !error.empty());
}

JAGE_TEST(movement, a_figure_whose_animator_is_off_gathers_no_events) {
    Figure f;
    document(kLean, R"("in":0,"out":0,"parts":[{"kind":"signal","event":"on"},{"kind":"signal","event":"off","at":"end"}])");
    f.tick(2);
    f.world.get<an::Animator>(f.e)->enabled = false;
    for (int i = 0; i < 20; ++i) {
        JAGE_CHECK(i % 2 == 0 ? an::put_modifier(f.world, f.e, kLean) : an::take_modifier(f.world, f.e, kLean));
        f.tick(3);
    }
    JAGE_CHECK(f.world.get_read<an::AnimationEvents>(f.e)->events.empty());
}

JAGE_TEST(movement, three_at_once_keep_every_rule_between_them) {
    Figure f;
    document(kLean, R"("group":"leg","in":0,"out":0,"parts":[{"kind":"pace","walk":0.8},)" + layer(kLeanClip) + "]");
    document(kBow, R"("rank":1,"in":0,"out":0,"parts":[{"kind":"pace","walk":0.5,"not_possible":["jump"]},)" + layer(kBowClip) + "]");
    document(kThird, R"("rank":2,"group":"leg","in":0,"out":0,"parts":[{"kind":"pace","walk":[1,0.2],"not_possible":["climb"]}])");
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean) && an::put_modifier(f.world, f.e, kBow) && an::put_modifier(f.world, f.e, kThird, {.strength = 0.5f}));
    const auto can = [&](an::MoveAbility a) { return an::pace_of(f.world, f.e).can(a); };
    f.tick(3);
    // the weaker of the group waits, the paces of the others multiply, the higher layer shows, one that forbids is enough
    JAGE_CHECK(near(an::pace_of(f.world, f.e).walk, 0.4f, 1e-4f) && near(f.angle(kSpine), -40, 0.1f) && !can(an::MoveAbility::Jump) && can(an::MoveAbility::Climb));
    JAGE_CHECK(an::take_modifier(f.world, f.e, kLean));
    f.tick(3);
    JAGE_CHECK(near(an::pace_of(f.world, f.e).walk, 0.3f, 1e-4f) && near(f.angle(kSpine), -40, 0.1f) && !can(an::MoveAbility::Jump) && !can(an::MoveAbility::Climb));
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean) && an::take_modifier(f.world, f.e, kBow));
    f.tick(3);
    JAGE_CHECK(near(an::pace_of(f.world, f.e).walk, 0.8f, 1e-4f) && near(f.angle(kSpine), 60, 0.1f) && can(an::MoveAbility::Jump) && can(an::MoveAbility::Climb));
}

// What the row says is what the figure does, and the causes come to it; what waits, rests or is covered causes nothing.
JAGE_TEST(movement, several_at_once_say_what_they_come_to_and_who_causes_it) {
    Figure f(R"(,"parts":[{"kind":"pace","walk":0.9}])");
    document(kLean, R"("group":"leg","in":0,"out":0,"parts":[{"kind":"pace","walk":[1,0.5],"not_possible":["jump"]},)" + layer(kLeanClip) + "]");
    document(kBow, R"("rank":1,"in":0,"out":0,"parts":[{"kind":"pace","walk":0.8,"run":0.7,"not_possible":["jump","climb"]},)" + layer(kBowClip, R"(,"weight":0.75,"body":["spine","left_arm"])") +
                        R"(,{"kind":"balance","footing":0.65},{"kind":"takes","tags":["bowed"]}])");
    document(kThird, R"("rank":2,"group":"leg","in":0,"out":0,"parts":[{"kind":"pace","sprint":0.1},{"kind":"takes","tags":["third"]}])");
    JAGE_CHECK(an::together_on(f.world, f.e).empty());
    f.walk(true);
    f.tick(60);
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean, {.strength = 0.6f}) && an::put_modifier(f.world, f.e, kBow) && an::put_modifier(f.world, f.e, kThird, {.strength = 0.5f}));
    f.tick(3);
    const std::vector<an::TogetherRow> rows = an::together_on(f.world, f.e);
    const auto row = [&](an::TogetherWhat what, std::string_view name) -> an::TogetherRow {
        for (const an::TogetherRow& r : rows) if (r.what == what && r.name == name) return r;
        return {};
    };
    const auto causes = [](const an::TogetherRow& r) { std::vector<std::uint64_t> out; for (const an::TogetherCause& c : r.causes) out.push_back(c.modifier); return out; };
    using Ids = std::vector<std::uint64_t>;
    // the highest first, the state of the graph last; the factors come to what the controllers read
    const an::TogetherRow walk = row(an::TogetherWhat::Pace, "walk"), run = row(an::TogetherWhat::Pace, "run");
    JAGE_CHECK(causes(walk) == Ids({kBow, kLean, 0}) && near(walk.causes[0].value, 0.8f, 1e-5f) && near(walk.causes[1].value, 0.7f, 1e-5f) && near(walk.causes[2].value, 0.9f, 1e-5f));
    JAGE_CHECK(walk.value == an::pace_of(f.world, f.e).walk && near(walk.value, 0.8f * 0.7f * 0.9f, 1e-5f));
    const auto footing = row(an::TogetherWhat::Balance, "footing");
    JAGE_CHECK(causes(footing) == Ids({kBow}) && near(footing.value, 0.65f, 1e-5f));
    JAGE_CHECK(causes(run) == Ids({kBow}) && near(run.value, 0.7f, 1e-5f) && row(an::TogetherWhat::Pace, "sprint").causes.empty());
    JAGE_CHECK(causes(row(an::TogetherWhat::NotPossible, "jump")) == Ids({kBow, kLean}) && causes(row(an::TogetherWhat::NotPossible, "climb")) == Ids({kBow}));
    JAGE_CHECK(causes(row(an::TogetherWhat::Takes, "bowed")) == Ids({kBow}) && row(an::TogetherWhat::Takes, "third").causes.empty());
    // on the trunk the higher layer shows by three quarters and leaves the rest to the one below it, on a leg that one shows alone
    const an::TogetherRow trunk = row(an::TogetherWhat::Body, "spine"), leg = row(an::TogetherWhat::Body, "left_leg");
    JAGE_CHECK(causes(trunk) == Ids({kBow, kLean}) && near(trunk.causes[0].value, 0.75f, 1e-5f) && near(trunk.causes[1].value, 0.25f * 0.6f, 1e-5f) && near(trunk.value, 1 - 0.25f * 0.4f, 1e-5f));
    JAGE_CHECK(causes(leg) == Ids({kLean}) && near(leg.value, 0.6f, 1e-5f));
    JAGE_CHECK(near(f.angle(kSpine), 0.75f * -40 + 0.25f * 0.6f * 60, 1.5f));
    for (const std::uint64_t id : {kLean, kBow, kThird}) JAGE_CHECK(an::take_modifier(f.world, f.e, id));
    f.tick(3);
    const std::vector<an::TogetherRow> left = an::together_on(f.world, f.e);
    JAGE_CHECK(left.size() == 1 && left[0].name == "walk" && causes(left[0]) == Ids({0}));
}

// A saved world and a record of the figure, as a server hands it to another, both taken while one comes in, one goes out and one holds for its steps.
JAGE_TEST(movement, a_figure_saved_or_handed_over_goes_on_where_it_was) {
    Figure f;
    document(kLean, R"("in":0.5,"out":0.5,"parts":[{"kind":"signal","event":"on"},{"kind":"signal","event":"off","at":"end"},{"kind":"pace","walk":[1,0.5]},)" + layer(kLimpClip, R"(,"in_step":true)") + "]");
    document(kBow, R"("in":0,"out":0.8,"parts":[{"kind":"signal","event":"off","at":"end"},{"kind":"pace","walk":0.9},)" + layer(kBowClip) + "]");
    document(kThird, R"("in":0,"out":0.3,"hold":{"steps":5},"parts":[{"kind":"signal","event":"step","at":"foot_down"}])");
    f.walk(true);
    f.tick(40);
    JAGE_CHECK(an::put_modifier(f.world, f.e, kBow) && an::put_modifier(f.world, f.e, kThird, {.seed = 7}));
    f.tick(20);
    JAGE_CHECK(an::put_modifier(f.world, f.e, kLean, {.strength = 0.7f, .direction = 30}) && an::take_modifier(f.world, f.e, kBow));
    f.tick(10);
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(ecs::capture(f.world, bytes, error));
    const auto snapshot = ecs::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snapshot != nullptr);
    ecs::World loaded, other;
    JAGE_CHECK(snapshot != nullptr && ecs::restore(loaded, *snapshot, error));
    const ecs::Entity handed = other.create<sc::Transform, an::Animator, an::CapsuleMotion, an::AnimatorState, an::MoveModifiers>();
    std::vector<schema::Issue> lost;
    const auto hand = [&]<typename C>(std::type_identity<C>) {
        const schema::Type& t = *schema::find_type(schema::StructTraits<C>::name);
        JAGE_CHECK(schema::from_json(t, parsed(js::write(schema::to_json(t, f.world.get_read<C>(f.e)))), other.get<C>(handed), lost));
    };
    hand(std::type_identity<sc::Transform>{}), hand(std::type_identity<an::Animator>{}), hand(std::type_identity<an::CapsuleMotion>{});
    hand(std::type_identity<an::AnimatorState>{}), hand(std::type_identity<an::MoveModifiers>{});
    JAGE_CHECK(lost.empty());
    std::uint32_t off = 0, steps = 0;
    int again = 0;  // what was told before
    for (int i = 0; i < 240; ++i) {
        for (ecs::World* w : {&f.world, &loaded, &other}) { an::tick_world(*w, kTick); an::tick_modifiers(*w, kTick); }
        const std::string own = moves_text(f);
        off += moves_text(loaded, f.e) != own || ecs::world_hash(loaded) != ecs::world_hash(f.world) ? 1 : 0;
        off += moves_text(other, handed) != own ? 1 : 0;
        steps += static_cast<std::uint32_t>(f.events("step"));
        for (const auto& [w, e] : {std::pair{&loaded, f.e}, std::pair{&other, handed}}) for (const an::AnimationEventRecord& r : w->get_read<an::AnimationEvents>(e)->events) {
            const std::string_view name = schema::intern_text(r.name);
            again += name == "on" || name == "off" ? 1 : 0;
        }
    }
    std::printf("    %d signals come again\n", again);
    JAGE_CHECK(off == 0 && steps > 0 && f.moves().active.size() == 1 && again == 0);
}

// The same course with the system of the modifiers and without it.
JAGE_TEST(movement, a_figure_nothing_lies_on_hashes_as_before) {
    std::vector<std::uint64_t> hashes[2];
    for (int with = 0; with < 2; ++with) {
        Figure f;
        for (int i = 0; i < 180; ++i) {
            if (i == 40) f.walk(true);
            if (i == 130) f.walk(false);
            an::tick_world(f.world, kTick);
            if (with == 1) an::tick_modifiers(f.world, kTick);
            hashes[with].push_back(ecs::world_hash(f.world));
        }
        JAGE_CHECK(!f.world.has<an::MoveModifiers>(f.e));
    }
    JAGE_CHECK(hashes[0] == hashes[1] && hashes[0].front() != hashes[0].back());
}

// Prints what modifiers cost a figure in a tick and a frame; nothing is checked against a clock.
JAGE_TEST(movement, what_modifiers_cost_a_figure) {
    constexpr int kFigures = 200, kTicks = 120;
    const std::string lean = layer(kLeanClip), pace = R"({"kind":"pace","walk":[1,0.5]})";
    const std::string takes = R"({"kind":"takes","replace":[{"clip":)" + hex(kWalkClip) + R"(,"with":)" + hex(kLimpClip) + "}]}";
    struct Case { const char* name; int on; std::string parts; };
    const Case cases[] = {{"no modifier", 0, ""}, {"a layer", 1, lean}, {"takes", 1, takes}, {"a pace", 1, pace}, {"a signal", 1, R"({"kind":"signal","event":"breath","at":"foot_down"})"}, {"a layer and a pace", 1, lean + "," + pace}, {"three modifiers", 3, lean + "," + pace}};
    const auto crowd = [](Figure& f) {
        std::vector<ecs::Entity> all{f.e};
        while (all.size() < static_cast<std::size_t>(kFigures)) {
            all.push_back(f.world.create<sc::Transform, an::Animator, an::CapsuleMotion>());
            *f.world.get<an::Animator>(all.back()) = *f.world.get_read<an::Animator>(f.e);
        }
        f.tick(5);
        return all;
    };
    {   // a step of a slider while all of them play a state with parts
        Figure f(R"(,"parts":[)" + lean + "," + pace + "," + kSignals + "]");
        for (const ecs::Entity e : crowd(f)) f.world.get<an::AnimatorState>(e)->parameters[0] = 1;
        f.tick(30);
        const an::Graph g = edited(f, [](an::Graph& to) { to.layers[0].states[1].speed = 0.9f; });
        const std::int64_t t0 = jage::platform::monotonic_ns();
        an::change_graph(f.world, kGraph, g);
        std::printf("    an edit of the graph %d figures play, four parts on each: %.2f ms\n", kFigures, static_cast<double>(jage::platform::monotonic_ns() - t0) * 1e-6);
    }
    for (const Case& c : cases) {
        Figure f;
        document(kLean, R"("rank":1,"parts":[)" + c.parts + "]");
        document(kBow, R"("rank":2,"parts":[)" + layer(kBowClip) + R"(,{"kind":"pace","walk":[1,0.8]}])");
        document(kThird, R"("parts":[{"kind":"pace","run":[1,0.5],"not_possible":["sprint"]},{"kind":"signal","event":"breath","at":"foot_down"}])");
        const std::vector<ecs::Entity> all = crowd(f);
        const std::uint64_t ids[] = {kLean, kBow, kThird};
        for (const ecs::Entity e : all) for (int i = 0; i < c.on; ++i) JAGE_CHECK(an::put_modifier(f.world, e, ids[i]));
        f.tick(60);
        std::int64_t tick = 0, modifiers = 0, frame = 0;
        for (int i = 0; i < kTicks; ++i) {
            const std::int64_t t0 = jage::platform::monotonic_ns();
            an::tick_world(f.world, kTick);
            const std::int64_t t1 = jage::platform::monotonic_ns();
            an::tick_modifiers(f.world, kTick);
            const std::int64_t t2 = jage::platform::monotonic_ns();
            an::present_world(f.world, 1, static_cast<float>(kTick));
            const std::int64_t t3 = jage::platform::monotonic_ns();
            tick += t1 - t0;
            modifiers += t2 - t1;
            frame += t3 - t2;
        }
        const double each = 1.0 / (kFigures * kTicks);
        std::printf("    %s on each of %d figures: a figure's tick %.0f ns, its modifiers %.0f ns, its frame %.0f ns\n", c.name, kFigures, static_cast<double>(tick) * each, static_cast<double>(modifiers) * each, static_cast<double>(frame) * each);
        const std::int64_t t0 = jage::platform::monotonic_ns();
        std::size_t rows = 0;
        for (const ecs::Entity e : all) rows += an::together_on(f.world, e).size();
        std::printf("    what they come to together: %.1f us a figure, %zu rows\n", static_cast<double>(jage::platform::monotonic_ns() - t0) * 1e-3 / kFigures, rows / all.size());
    }
}
