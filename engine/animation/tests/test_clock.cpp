#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "jage/animation/animator.hpp"
#include "jage/animation/loop_time.hpp"
#include "jage/animation/modifiers.hpp"
#include "jage/core/json.hpp"
#include "jage/core/rng.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"

namespace an = jage::animation;

namespace {

an::Skeleton clock_rig() {
    an::Skeleton s;
    s.names = {"root", "hips", "spine", "head"};
    s.parents = {-1, 0, 1, 2};
    s.rest = {an::Bone{}, an::Bone{{0, 1, 0}, {}, {1, 1, 1}}, an::Bone{{0, 0.3f, 0}, {}, {1, 1, 1}}, an::Bone{{0, 0.4f, 0}, {}, {1, 1, 1}}};
    return s;
}

// a clip that turns the spine through a full swing, so every phase poses differently; an event at 0 on request
an::Clip clock_clip(const an::Skeleton& rig, bool loop, float duration = 1, bool event_at_zero = false) {
    an::ClipSource src;
    src.name = "swing";
    src.duration = duration;
    src.sample_rate = 30;
    src.settings.loop = loop;
    if (event_at_zero) src.events.push_back(an::ClipEvent{0, "zero", 0, 0, ""});
    an::BoneCurves spine;
    spine.bone = "spine";
    spine.has_r = true;
    const int frames = static_cast<int>(std::lround(static_cast<double>(duration) * 30));
    for (int k = 0; k <= frames; ++k) {
        const float t = static_cast<float>(k) / 30.0f, u = t / duration;
        const an::Quat q = an::qaxis_angle({0, 0, 1}, 0.6f * std::sin(6.2831853f * u) + 0.2f * u);
        const float v[4] = {q.x, q.y, q.z, q.w};
        for (int c = 0; c < 4; ++c) spine.r[c].keys.push_back(an::CurveKey{t, v[c], 0, 0, false});
    }
    src.bones = {spine};
    return an::compress(src, an::Compression{}, &rig);
}

// state 0 "Swing" with the given transitions to "B" and "C" (both the same clip); parameters Go and Start
an::Graph clock_graph(float speed, const std::vector<an::Transition>& out = {}) {
    an::Graph g;
    g.name = "clock";
    g.parameters.push_back(an::Parameter{"Go", an::ParameterType::Bool, 0});
    g.parameters.push_back(an::Parameter{"Start", an::ParameterType::Bool, 0});
    g.motions.push_back(an::Motion{"Swing", "1", an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
    an::Layer l;
    l.name = "Base Layer";
    an::Machine m;
    m.name = l.name;
    m.path = l.name;
    an::State swing, b, c;
    swing.name = "Swing";
    swing.path = "Base Layer.Swing";
    swing.motion = 0;
    swing.speed = speed;
    swing.transitions = out;
    b.name = "B"; b.path = "Base Layer.B"; b.motion = 0;
    c.name = "C"; c.path = "Base Layer.C"; c.motion = 0;
    l.states = {swing, b, c};
    m.states = {0, 1, 2};
    m.default_state = 0;
    l.machines.push_back(m);
    g.layers.push_back(l);
    an::Graph resolved;
    std::vector<std::string> issues;
    (void)an::graph_from_json(an::graph_to_json(g), resolved, issues);
    return resolved;
}

std::shared_ptr<an::Definition> clock_definition(const an::Skeleton& rig, const an::Clip& clip, float speed, const std::vector<an::Transition>& out = {}) {
    const an::Clip* clips[] = {&clip};
    return an::build_definition(clock_graph(speed, out), 0x51, rig, clips, {});
}

an::Transition exit_to(const char* destination, float exit_time, const char* condition) {
    an::Transition t;
    t.destination = destination;
    t.has_exit_time = exit_time >= 0;
    t.exit_time = exit_time;
    t.duration = 0;
    if (condition != nullptr) t.conditions.push_back(an::Condition{an::ConditionMode::If, condition, 0, -1});
    return t;
}

bool before_time(an::LoopTime a, an::LoopTime b) { return a.loops != b.loops ? a.loops < b.loops : a.fraction < b.fraction; }

// the tick (1-based) whose step carries the exact time from below `mark` to at or past it
std::uint64_t crossing_tick(an::LoopStep step, an::LoopTime mark);

// n steps of `s` in exact 64.64 arithmetic, what n ticks of the same step reach
an::LoopTime times(std::uint64_t n, an::LoopStep s) {
    const jage::core::Mul128 f = jage::core::mul128(n, s.fraction);
    return an::LoopTime{static_cast<std::int64_t>(n) * s.whole + static_cast<std::int64_t>(f.hi), f.lo};
}

std::uint64_t crossing_tick(an::LoopStep step, an::LoopTime mark) {
    std::uint64_t n = 1;
    while (before_time(times(n, step), mark)) ++n;
    return n;
}

bool same_bytes(const an::Pose& a, const an::Pose& b) { return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(an::Bone)) == 0; }

// the largest difference of any rotation component
float pose_difference(const an::Pose& a, const an::Pose& b) {
    float worst = 0;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) worst = std::max({worst, std::abs(a[i].r.x - b[i].r.x), std::abs(a[i].r.y - b[i].r.y), std::abs(a[i].r.z - b[i].r.z), std::abs(a[i].r.w - b[i].r.w)});
    return worst;
}

}  // namespace

// thirty days of steps reach the exact step-clock phase (a one-hour run proves the stepping exact), and its pose is the pose after one second
JAGE_TEST(clock, the_pose_after_thirty_days_equals_the_pose_after_one_second) {
    const an::Skeleton rig = clock_rig();
    for (const bool loop : {true, false}) {
        const an::Clip clip = clock_clip(rig, loop);
        const auto d = clock_definition(rig, clip, 1);
        for (const std::uint64_t rate : {30u, 240u}) {
            const double dt = 1.0 / static_cast<double>(rate);
            const an::LoopStep step = an::loop_step(dt);
            an::TickResult r;
            an::AnimatorState hour;
            an::reset(*d, hour);
            for (std::uint64_t k = 0; k < 3600 * rate; ++k) { r.events.clear(); an::tick(*d, hour, dt, false, r); }
            const bool exact = hour.layers[0].time == times(3600 * rate, step);
            const std::uint64_t month = 30ull * 86400ull * rate;
            an::AnimatorState late, early;
            an::reset(*d, late);
            an::reset(*d, early);
            late.layers[0].time = times(month, step);
            late.layers[0].previous_time = times(month - 1, step);
            for (int k = 0; k < 7; ++k) { r.events.clear(); an::tick(*d, late, dt, false, r); }
            for (std::uint64_t k = 0; k < rate + 7; ++k) { r.events.clear(); an::tick(*d, early, dt, false, r); }
            an::Pose a, b;
            an::evaluate(*d, late, 0.5f, false, a);
            an::evaluate(*d, early, 0.5f, false, b);
            const double t = an::current_state(*d, late, 0, {}).normalized_time;
            std::printf("    %s %llu Hz: one hour exact %d, 30 days + 7 steps normalised %.9f, pose %s the pose after 1 s + 7 steps (%.3g)\n", loop ? "looped" : "one-shot",
                        static_cast<unsigned long long>(rate), exact ? 1 : 0, t, same_bytes(a, b) ? "equals" : "differs from", static_cast<double>(pose_difference(a, b)));
            JAGE_CHECK(exact);
            JAGE_CHECK(late.layers[0].time == times(month + 7, step) && t == an::normalized(times(month + 7, step)));
            JAGE_CHECK(same_bytes(a, b));
        }
    }
}

// NormalizedTime and the loop count run on where the float time dropped its whole loops (1024) and the 16-bit count stopped (65535)
JAGE_TEST(clock, normalized_time_runs_on_past_a_thousand_and_twenty_four_loops) {
    const an::Skeleton rig = clock_rig();
    for (const bool loop : {true, false}) {
        const an::Clip clip = clock_clip(rig, loop);
        const auto d = clock_definition(rig, clip, 1);
        an::AnimatorState s;
        an::reset(*d, s);
        JAGE_CHECK(an::play(*d, s, 0, "Swing", 1023.9f));
        s.layers[0].loops = 65535;
        double before = an::current_state(*d, s, 0, {}).normalized_time, worst = 0, smallest = 1;
        an::TickResult r;
        for (int k = 0; k < 10; ++k) {
            r.events.clear();
            an::tick(*d, s, 1.0 / 30.0, false, r);
            const double now = an::current_state(*d, s, 0, {}).normalized_time;
            worst = std::max(worst, std::abs(now - before - 1.0 / 30.0));
            smallest = std::min(smallest, now - before);
            before = now;
        }
        std::printf("    %s: normalised %.9f after crossing 1024, smallest step %.9f, loops %llu\n", loop ? "looped" : "one-shot", before, smallest, static_cast<unsigned long long>(s.layers[0].loops));
        JAGE_CHECK(before > 1024 && worst < 1e-12 && s.layers[0].loops == 65536);
    }
}

// a negative speed wraps below zero exactly: after an hour backwards the time is the exact step count and the pose that of its phase
JAGE_TEST(clock, a_negative_speed_wraps_exactly) {
    const an::Skeleton rig = clock_rig();
    const an::Clip clip = clock_clip(rig, true);
    const auto d = clock_definition(rig, clip, -1);
    an::AnimatorState s, phase;
    an::reset(*d, s);
    an::reset(*d, phase);
    an::TickResult r;
    const std::uint64_t n = 3600 * 30;
    for (std::uint64_t k = 0; k < n; ++k) { r.events.clear(); an::tick(*d, s, 1.0 / 30.0, false, r); }
    const an::LoopTime want = times(n, an::loop_step(-1.0 / 30.0));
    phase.layers[0].time = an::LoopTime{-1, want.fraction};
    an::Pose a, b;
    an::evaluate(*d, s, 0.5f, false, a);
    an::evaluate(*d, phase, 0.5f, false, b);
    const double t = an::current_state(*d, s, 0, {}).normalized_time;
    std::printf("    speed -1, one hour at 30 Hz: normalised %.9f (exact %.9f), loops %lld, pose %s the phase's\n", t, an::normalized(want), static_cast<long long>(s.layers[0].time.loops), same_bytes(a, b) ? "equals" : "differs from");
    JAGE_CHECK(s.layers[0].time == want && t == an::normalized(want) && std::abs(t + 3600) < 1e-9);
    JAGE_CHECK(same_bytes(a, b));
}

// a crowd member's phase after n steps is n times the step modulo one, to the last of its 64 bits
JAGE_TEST(clock, a_crowd_phase_after_n_steps_is_n_steps_modulo_one) {
    const double dt = 1.0 / 30.0;
    const float speed = 1.1f, duration = 1.37f;
    const std::uint64_t n = 3600 * 30;
    std::uint64_t phase = 0;
    for (std::uint64_t k = 0; k < n; ++k) phase = an::crowd_phase_after(phase, dt, speed, duration);
    const std::uint64_t want = jage::core::mul128(n, an::loop_fraction(dt * static_cast<double>(speed) / static_cast<double>(duration))).lo;
    std::printf("    one hour at 30 Hz: phase %.17f, exact %.17f, bucket %u of 41\n", an::fraction_of(phase), an::fraction_of(want), an::phase_bucket(phase, 41));
    JAGE_CHECK(phase == want);
    JAGE_CHECK(an::phase_bucket(0, 41) == 0 && an::phase_bucket(~0ull, 41) == 40 && an::phase_bucket(want, 41) == static_cast<std::uint32_t>(std::floor(an::fraction_of(want) * 41)));
}

// spring bones take exactly the whole 1/60 s sub-steps the frames add up to, here an hour on a 60.003 Hz display
JAGE_TEST(clock, spring_substeps_follow_the_frames_exactly) {
    const float dt = static_cast<float>(0.99995 / 60.0);
    const std::uint64_t frames = 3600 * 60;
    an::SpringState st;
    std::uint64_t steps = 0;
    for (std::uint64_t f = 0; f < frames; ++f) steps += an::spring_substeps(st, dt);
    int exponent = 0;
    const double mantissa = std::frexp(static_cast<double>(dt), &exponent);
    const auto m = static_cast<std::uint64_t>(std::ldexp(mantissa, 24));
    const std::uint64_t want = (frames * m * 60) >> (24 - exponent);
    std::printf("    %llu frames of %.9g s: %llu sub-steps, exact %llu\n", static_cast<unsigned long long>(frames), static_cast<double>(dt), static_cast<unsigned long long>(steps), static_cast<unsigned long long>(want));
    JAGE_CHECK(steps == want);
}

// a sprung arm, a twist joint on the elbow and a hand 25 cm on, on a body that walks a circle; the forearm's model rotation per frame; `chain` is the first sprung bone
std::vector<an::Quat> sprung_forearm(double fps, double seconds, float speed, float turn, int chain) {
    an::Skeleton s;
    s.names = {"root", "shoulder", "elbow", "twist", "hand"};
    s.parents = {-1, 0, 1, 2, 2};
    s.rest = {an::Bone{}, an::Bone{{0.2f, 1.5f, 0}, {}, {1, 1, 1}}, an::Bone{{0.05f, -0.28f, -0.04f}, {}, {1, 1, 1}}, an::Bone{}, an::Bone{{0.09f, -0.12f, 0.2f}, {}, {1, 1, 1}}};
    an::SpringState st;
    an::spring_chain_bones(s, chain, st.bones);
    std::vector<an::Quat> out;
    const int frames = static_cast<int>(seconds * fps);
    for (int f = 0; f < frames; ++f) {
        const float t = static_cast<float>(f / fps), yaw = turn * t;
        an::PoseSpace ps;
        ps.skeleton = &s;
        ps.local = s.rest;
        ps.build();
        const float r = turn != 0 ? speed / turn : 0;
        const an::Vec3 at = turn != 0 ? an::Vec3{r * (1 - std::cos(yaw)), 0, r * std::sin(yaw)} : an::Vec3{0, 0, speed * t};
        an::spring_step(ps, st, an::SpringParams{}, {}, an::Bone{at, an::qaxis_angle({0, 1, 0}, yaw), {1, 1, 1}}, static_cast<float>(1.0 / fps));
        out.push_back(ps.model[2].r);
    }
    return out;
}

float degrees_between(an::Quat a, an::Quat b) { return an::qangle(an::qnormalize(an::qmul(a, an::qconj(b)))) * 57.29578f; }

JAGE_TEST(clock, a_twist_joint_without_length_never_rolls_the_bone_it_sits_on) {
    for (const int chain : {1, 2}) for (const double fps : {60.0, 90.0, 120.0, 144.0}) {
        const auto drawn = sprung_forearm(fps, 3, 1.2f, 0.4f, chain);
        float worst = 0;
        for (std::size_t f = drawn.size() / 2; f < drawn.size(); ++f) worst = std::max(worst, degrees_between(drawn[f], drawn[f - 1]));
        std::printf("    chain from the %s, %.0f fps: the forearm turns %.3f degrees at most from frame to frame\n", chain == 1 ? "shoulder" : "elbow", fps, static_cast<double>(worst));
        JAGE_CHECK(worst < 0.5f);
    }
}

JAGE_TEST(clock, a_sprung_bone_hangs_the_same_at_every_frame_rate) {
    const an::Quat want = sprung_forearm(60, 3, 5, 3, 1).back();
    for (const double fps : {30.0, 75.0, 90.0, 120.0, 144.0, 240.0}) {
        const auto drawn = sprung_forearm(fps, 3, 5, 3, 1);
        float worst = 0;
        for (std::size_t f = drawn.size() / 2; f < drawn.size(); ++f) worst = std::max(worst, degrees_between(drawn[f], want));
        std::printf("    %.0f fps: %.3f degrees at most from the bone at 60 fps\n", fps, static_cast<double>(worst));
        JAGE_CHECK(worst < 1.0f);
    }
}

// an exit time fires in the tick that crosses it, in every loop of a looping state, on a one-shot state and past the first loop
JAGE_TEST(clock, an_exit_time_fires_in_the_tick_that_crosses_it) {
    const an::Skeleton rig = clock_rig();
    const double dt = 1.0 / 60.0;
    an::TickResult r;
    const an::Clip loop1 = clock_clip(rig, true);
    const auto d = clock_definition(rig, loop1, 1, {exit_to("Base Layer.B", 0.5f, "Go")});
    const an::LoopStep step = an::loop_step(dt);
    int on_time = 0;
    for (std::int64_t k = 0; k < 10; ++k) {
        an::AnimatorState s;
        an::reset(*d, s);
        std::uint64_t ticks = 0;
        for (; ticks < static_cast<std::uint64_t>(k) * 60 + 6; ++ticks) { r.events.clear(); an::tick(*d, s, dt, false, r); }
        (void)an::set_parameter(*d, s, 0, 1);
        for (int i = 0; i < 200 && s.layers[0].state == 0; ++i, ++ticks) { r.events.clear(); an::tick(*d, s, dt, false, r); }
        if (s.layers[0].state == 1 && ticks == crossing_tick(step, an::LoopTime{k, 1ull << 63})) ++on_time;
    }
    std::printf("    looping 1 s, exit 0.5 at 60 Hz: left in the crossing tick in %d of 10 loops\n", on_time);
    JAGE_CHECK(on_time == 10);
    struct Case { const char* name; bool loop; float duration; float exit; };
    for (const Case c : {Case{"one-shot 5 s, exit 0.75", false, 5, 0.75f}, Case{"looping 2.5 s, exit 2", true, 2.5f, 2}}) {
        const an::Clip clip = clock_clip(rig, c.loop, c.duration);
        const auto dc = clock_definition(rig, clip, 1, {exit_to("Base Layer.B", c.exit, nullptr)});
        an::AnimatorState s;
        an::reset(*dc, s);
        std::uint64_t left = 0;
        for (std::uint64_t i = 1; i <= 2000 && left == 0; ++i) { r.events.clear(); an::tick(*dc, s, dt, false, r); if (s.layers[0].state == 1) left = i; }
        const std::uint64_t want = crossing_tick(an::loop_step(dt / static_cast<double>(c.duration)), an::loop_time(static_cast<double>(c.exit)));
        std::printf("    %s at 60 Hz: left in tick %llu, the crossing tick %llu\n", c.name, static_cast<unsigned long long>(left), static_cast<unsigned long long>(want));
        JAGE_CHECK(left == want);
    }
}

// a source interruption by an exit time lands in the loop it falls in while a long transition runs
JAGE_TEST(clock, an_interruption_crosses_a_loop_boundary_on_time) {
    const an::Skeleton rig = clock_rig();
    const double dt = 1.0 / 60.0;
    const an::Clip clip = clock_clip(rig, true);
    an::Transition fade = exit_to("Base Layer.B", -1, "Start");
    fade.duration = 10;
    fade.interruption = an::Interruption::Source;
    const auto d = clock_definition(rig, clip, 1, {exit_to("Base Layer.C", 0.5f, "Go"), fade});
    an::AnimatorState s;
    an::reset(*d, s);
    an::TickResult r;
    std::uint64_t ticks = 0;
    for (; ticks < 6 * 60 + 6; ++ticks) { r.events.clear(); an::tick(*d, s, dt, false, r); }
    (void)an::set_parameter(*d, s, 0, 1);
    (void)an::set_parameter(*d, s, 1, 1);
    bool faded = false;
    for (int i = 0; i < 400 && s.layers[0].state != 2; ++i, ++ticks) { r.events.clear(); an::tick(*d, s, dt, false, r); faded = faded || s.layers[0].next == 1; }
    const std::uint64_t want = crossing_tick(an::loop_step(dt), an::LoopTime{6, 1ull << 63});
    std::printf("    interrupted in tick %llu, the tick crossing 6.5 is %llu, fade started %d\n", static_cast<unsigned long long>(ticks), static_cast<unsigned long long>(want), faded ? 1 : 0);
    JAGE_CHECK(faded && s.layers[0].state == 2 && ticks == want);
}

// an event at clip time 0 of a looping clip fires on entry and once per loop, also when the clip is a whole number of ticks long
JAGE_TEST(clock, an_event_at_time_zero_fires_on_entry_and_once_per_loop) {
    const an::Skeleton rig = clock_rig();
    const an::Clip clip = clock_clip(rig, true, 1, true);
    const auto d = clock_definition(rig, clip, 1);
    an::AnimatorState s;
    an::reset(*d, s);
    an::TickResult r;
    int fired = 0;
    for (int i = 0; i < 6030; ++i) { r.events.clear(); an::tick(*d, s, 1.0 / 60.0, false, r); fired += static_cast<int>(r.events.size()); }
    std::printf("    1 s loop at 60 Hz, 100.5 loops: the event at 0 fired %d times\n", fired);
    JAGE_CHECK(fired == 101);
}

// Version 1 times migrate through the exact clock layout and retain the tick.
JAGE_TEST(clock, version_one_animator_and_crowd_data_migrate) {
    namespace j = jage::core::json;
    namespace sc = jage::schema;
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(R"({"graph": 81, "parameters": [], "layers": [{"state": 0, "time": 3.25, "next_time": 0.5, "previous_time": -0.25, "loops": 7}], "tick": 4})", v, e));
    const sc::Type* animator = sc::find_type("AnimatorState");
    an::AnimatorState st;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(animator != nullptr && sc::from_json(*animator, v, &st, issues) && st.layers.size() == 1);
    const an::AnimatorLayerState& ls = st.layers[0];
    JAGE_CHECK(ls.time == (an::LoopTime{3, 1ull << 62}) && ls.next_time == (an::LoopTime{0, 1ull << 63}) && ls.previous_time == (an::LoopTime{-1, 3ull << 62}) && ls.loops == 7 && st.tick == 4);
    j::Value c;
    JAGE_CHECK(j::parse(R"({"phase": 0.75, "speed": 1.5})", c, e));
    an::CrowdMember m;
    JAGE_CHECK(sc::from_json(*sc::find_type("CrowdMember"), c, &m, issues) && m.phase == 3ull << 62 && m.speed == 1.5f);
    std::printf("    AnimatorState version %u (%u bytes), AnimatorLayerState version %u, CrowdMember version %u\n", animator->version, static_cast<unsigned>(animator->size), sc::find_type("AnimatorLayerState")->version, sc::find_type("CrowdMember")->version);
    JAGE_CHECK(animator->version == 3);
    j::Value capsule;
    JAGE_CHECK(j::parse(R"({"velocity": [0,0,3], "animation_velocity": [0,0,1]})", capsule, e));
    an::CapsuleMotion motion;
    const auto* type = sc::find_type("CapsuleMotion");
    JAGE_CHECK(type != nullptr && sc::from_json(*type, capsule, &motion, issues));
    JAGE_CHECK(motion.velocity.z == 3 && motion.animation_velocity.z == 1);
    JAGE_CHECK(type != nullptr && type->version == 2 && std::ranges::any_of(type->fields, [](const auto& f) { return f.name == "velocity" && f.predicted; }));
}
