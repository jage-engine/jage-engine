// `jage tween`: the package's facts, the ease table with its accuracy and digests, and the loads of the plan's bench (manual 43).
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "internal.hpp"
#include "jage/core/command.hpp"
#include "jage/core/rng.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"

namespace jage::tween {
namespace {

std::string_view option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback = {}) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return args[i + 1];
    return fallback;
}
bool number(std::string_view text, std::uint32_t& out) {
    const auto r = std::from_chars(text.data(), text.data() + text.size(), out);
    return r.ec == std::errc() && r.ptr == text.data() + text.size();
}

int cmd_info() {
    std::printf("tween: simulation tier (Predicted group) and presentation stage (Presentation group)\n");
    for (const char* name : {"tween.drain", "tween.transform", "tween.fields", "tween.world", "tween.delays", "tween.events", "tween.dispatch", "tween.present.frame", "tween.present.late"}) {
        const schema::SystemType& s = schema::declared_system(name);
        std::printf("system %s order %d writes %zu reads %zu\n", name, s.order, s.writes.size(), s.reads.size());
    }
    std::printf("hot clock %zu B, cold spec %zu B\n", sizeof(TweenClock), sizeof(TweenSpec));
    std::printf("lanes (hot + cold): TweenPosition %zu + %zu B, TweenRotation %zu + %zu B, TweenScale %zu + %zu B, TweenChannels %zu + %zu B, TweenFields %zu + %zu B (%u inline tracks of %zu + %zu B)\n",
                sizeof(TweenPosition), sizeof(TweenPositionSpec), sizeof(TweenRotation), sizeof(TweenRotationSpec), sizeof(TweenScale), sizeof(TweenScaleSpec),
                sizeof(TweenChannels), sizeof(TweenChannelSpecs), sizeof(TweenFields), sizeof(TweenFieldSpecs), 2u, sizeof(TweenFieldTrack), sizeof(TweenSpec));
    std::printf("components: TweenEvents %zu B, TweenDelays %zu B, TweenSettings %zu B\n", sizeof(TweenEvents), sizeof(TweenDelays), sizeof(TweenSettings));
    std::printf("fields write set: %zu component types\n", detail::writable_types().size());
    std::printf("eases: %u, table %zu B (%zu B per ease), digest %016llx\n", static_cast<unsigned>(kEaseCount), sizeof(EaseTable) * kEaseCount, sizeof(EaseTable),
                static_cast<unsigned long long>(ease_table_digest()));
    std::printf("keep steps default %u\n", static_cast<unsigned>(kDefaultKeepSteps));
    return 0;
}

int cmd_eases(std::span<const std::string_view> a) {
    std::uint32_t samples = 1000000;
    if (const std::string_view s = option(a, "--samples"); !s.empty() && (!number(s, samples) || samples == 0)) { std::printf("--samples takes a count above 0\n"); return 2; }
    std::printf("table digest %016llx\n", static_cast<unsigned long long>(ease_table_digest()));
    for (std::uint16_t i = 0; i < kEaseCount; ++i) {
        const auto e = static_cast<Ease>(i);
        double worst = 0;
        for (std::uint32_t k = 1; k < samples; ++k) {
            const double t = static_cast<double>(k) / static_cast<double>(samples);
            worst = std::max(worst, std::fabs(static_cast<double>(evaluate(e, t)) - reference(e, t)));
        }
        std::printf("%-13s %-11s max error %.2e digest %016llx\n", std::string(ease_name(e)).c_str(), i == 0 ? "identity" : ease_is_closed_form(e) ? "closed form" : "table",
                    worst, static_cast<unsigned long long>(evaluation_digest(e, samples)));
    }
    return 0;
}

// One world stepped by the three tween systems alone: no other module's system takes time.
struct Bench {
    ecs::World world;
    detail::State state{world, 30};
    std::vector<ecs::SystemDesc> systems = detail::phase_systems(state);
    void step() {
        world.advance_tick();
        run_systems(world, systems);
        world.playback();
    }
};

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0.0 : v[v.size() / 2];
}

Spec endless(Ease e, double duration, Loop loop) {
    Spec s;
    s.duration = duration;
    s.ease = e;
    s.loops = -1;
    s.loop = loop;
    return s;
}

void fill(Bench& b, char load, std::uint32_t n) {
    auto rng = core::Rng::stream(1077, "tween-bench", 0, static_cast<std::uint64_t>(load));
    const ecs::TypeId transform[] = {ecs::type_id<scene::Transform>()};
    const ecs::TypeId value[] = {ecs::type_id<TweenProbeValue>()};
    FieldBinding fb = bind(&TweenProbeValue::value);
    FieldBinding tint = bind(&TweenProbeValue::tint);
    for (std::uint32_t i = 0; i < n; ++i) {
        const auto f = static_cast<float>(i % 997);
        if (load == 'A') {
            const ecs::Entity e = b.world.create(value);
            (void)field(b.world, e, fb, tween::value(static_cast<double>(f) + 1.0), endless(Ease::OutQuad, 1.0 + rng.uniform(), Loop::Yoyo));
            continue;
        }
        const ecs::Entity e = b.world.create(transform);
        if (load == 'B' || load == 'C') {
            (void)move(b.world, e, {f, 1.0f, -f}, endless(Ease::OutQuad, 1.0 + rng.uniform(), Loop::Yoyo));
            if (load == 'C') {
                (void)rotate(b.world, e, schema::Quat{0, 0.70710678f, 0, 0.70710678f}, endless(Ease::InOutSine, 1.5 + rng.uniform(), Loop::Yoyo));
                (void)scale(b.world, e, {2, 2, 2}, endless(Ease::OutBack, 0.75 + rng.uniform(), Loop::Yoyo));
            }
            continue;
        }
        // D: every lane, every ease, every loop mode
        const auto ease = static_cast<Ease>(i % kEaseCount);
        const auto loop = static_cast<Loop>(i % 3);
        const double d = 0.25 + rng.uniform() * 2.0;
        switch (i % 6) {
            case 0: (void)move(b.world, e, {f, 2, 0}, endless(ease, d, loop)); break;
            case 1: (void)rotate(b.world, e, schema::Quat{0.5f, 0.5f, 0.5f, 0.5f}, endless(ease, d, loop)); break;
            case 2: (void)rotate_euler(b.world, e, {0, 720, 30}, endless(ease, d, loop)); break;
            case 3: (void)scale(b.world, e, {0.5f, 3, 0.5f}, endless(ease, d, loop)); break;
            case 4: {
                (void)b.world.add(e, ecs::type_id<TweenProbeValue>());
                (void)field(b.world, e, fb, tween::value(static_cast<double>(f)), endless(ease, d, loop));
                break;
            }
            default: {
                (void)b.world.add(e, ecs::type_id<TweenProbeValue>());
                (void)field(b.world, e, tint, tween::value(0.2, 0.4, 0.8, 0.5), endless(ease, d, loop));
                break;
            }
        }
    }
}

int run_load(char load, std::uint32_t n, std::uint32_t workers, std::uint32_t steps, std::uint32_t rounds) {
    if (jobs::started()) jobs::stop();
    jobs::start(workers);
    Bench b;
    b.world.set_phase_execution(workers <= 1 ? ecs::PhaseExecution::Inline : ecs::PhaseExecution::Auto);
    fill(b, load, n);
    for (int i = 0; i < 5; ++i) b.step();
    std::vector<double> per_round;
    for (std::uint32_t r = 0; r < rounds; ++r) {
        std::vector<double> per_step;
        for (std::uint32_t s = 0; s < steps; ++s) {
            const std::int64_t t0 = platform::monotonic_ns();
            b.step();
            per_step.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1e6);
        }
        per_round.push_back(median(per_step));
    }
    std::printf("load %c: %u tweened entities, %u worker(s): median %.4f ms per step (rounds", load, n, workers, median(per_round));
    for (const double v : per_round) std::printf(" %.4f", v);
    std::printf("); phases inline %llu, pool %llu\n", static_cast<unsigned long long>(b.world.phase_stats().inline_phases),
                static_cast<unsigned long long>(b.world.phase_stats().parallel_phases));
    jobs::stop();
    return 0;
}

// The Fields write set: load A with the superset fixed at attach against the one type it tweens, steps interleaved.
int run_write_set(std::uint32_t n, std::uint32_t workers, std::uint32_t steps, std::uint32_t rounds) {
    if (jobs::started()) jobs::stop();
    jobs::start(workers);
    Bench full, one;
    std::size_t superset = 0;
    for (ecs::SystemDesc& d : one.systems) {
        if (d.name != "tween.fields") continue;
        superset = d.writes.size();
        d.writes = {ecs::type_id<TweenFields>(), ecs::type_id<TweenFieldSpecs>(), ecs::type_id<TweenEvents>(), ecs::type_id<TweenProbeValue>()};
    }
    for (Bench* b : {&full, &one}) {
        b->world.set_phase_execution(workers <= 1 ? ecs::PhaseExecution::Inline : ecs::PhaseExecution::Auto);
        fill(*b, 'A', n);
        for (int i = 0; i < 5; ++i) b->step();
    }
    auto timed = [](Bench& b) {
        const std::int64_t t0 = platform::monotonic_ns();
        b.step();
        return static_cast<double>(platform::monotonic_ns() - t0);
    };
    std::vector<double> deltas;
    for (std::uint32_t r = 0; r < rounds; ++r) {
        std::vector<double> a, c;
        for (std::uint32_t s = 0; s < steps; ++s) { a.push_back(timed(full)); c.push_back(timed(one)); }
        deltas.push_back(median(a) - median(c));
        std::printf("write set round %u: %.1f us per step with %zu written types, %.1f us with 3\n", r, median(a) / 1e3, superset, median(c) / 1e3);
    }
    std::printf("write set: the superset costs %.2f us per step on load A, %u worker(s)\n", median(deltas) / 1e3, workers);
    jobs::stop();
    return 0;
}

// Nothing tweening: the Simulation's steps with the tween systems once against twice, per step.
int run_idle(std::uint32_t n, std::uint32_t steps, std::uint32_t rounds) {
    constexpr std::uint32_t kExtra = 8;
    if (jobs::started()) jobs::stop();
    jobs::start(1);
    ecs::World w;
    const ecs::TypeId value[] = {ecs::type_id<TweenProbeValue>()};
    for (std::uint32_t i = 0; i < n; ++i) (void)w.create(value);
    sim::Simulation once(w, 30);
    ecs::World w2;
    for (std::uint32_t i = 0; i < n; ++i) (void)w2.create(value);
    sim::Simulation more(w2, 30);
    std::string error;
    std::vector<std::shared_ptr<detail::State>> extra;
    for (std::uint32_t k = 0; k < kExtra; ++k) {
        extra.push_back(detail::attach_systems(more, &error));
        if (!extra.back()) { std::printf("an extra attach failed: %s\n", error.c_str()); return 1; }
    }
    auto per_step = [&](sim::Simulation& s) {
        const std::int64_t t0 = platform::monotonic_ns();
        s.run(steps);
        return static_cast<double>(platform::monotonic_ns() - t0) / steps;
    };
    std::vector<double> deltas;
    for (std::uint32_t r = 0; r < rounds; ++r) {
        const double a1 = per_step(once), b1 = per_step(more), b2 = per_step(more), a2 = per_step(once);
        const double a = (a1 + a2) / 2, b = (b1 + b2) / 2;
        deltas.push_back((b - a) / kExtra);
        std::printf("idle round %u: %.1f ns per step with the tween systems attached once, %.1f with %u more: %.2f ns per attach\n", r, a, b, kExtra, (b - a) / kExtra);
    }
    std::printf("idle: %u entities, nothing tweening: median %.2f ns per step for the three tween systems\n", n, median(deltas));

    // Frame-based idle cost: Simulation::frame() with presentation stage systems attached once against kExtra more, nothing on stage.
    auto per_frame = [&](sim::Simulation& s) {
        const std::int64_t t0 = platform::monotonic_ns();
        for (std::uint32_t k = 0; k < steps; ++k) (void)s.frame(16'666'667);
        return static_cast<double>(platform::monotonic_ns() - t0) / steps;
    };
    std::vector<double> frame_deltas;
    for (std::uint32_t r = 0; r < rounds; ++r) {
        const double a1 = per_frame(once), b1 = per_frame(more), b2 = per_frame(more), a2 = per_frame(once);
        const double a = (a1 + a2) / 2, b = (b1 + b2) / 2;
        frame_deltas.push_back((b - a) / kExtra);
        std::printf("idle frame round %u: %.1f ns per frame with tween systems attached once, %.1f with %u more: %.2f ns per attach\n", r, a, b, kExtra, (b - a) / kExtra);
    }
    std::printf("idle frame: %u entities, nothing on stage: median %.2f ns per frame for the tween systems\n", n, median(frame_deltas));
    jobs::stop();
    return 0;
}

// Inside the keep window: every track off, the kernels skip each chunk by its enable words.
int run_window(std::uint32_t n, std::uint32_t steps, std::uint32_t rounds) {
    if (jobs::started()) jobs::stop();
    jobs::start(1);
    Bench b;
    b.world.set_phase_execution(ecs::PhaseExecution::Inline);
    (void)set_keep_steps(b.world, 0xffffu);
    const ecs::TypeId transform[] = {ecs::type_id<scene::Transform>()};
    Spec s;
    s.duration = 0.05;
    for (std::uint32_t i = 0; i < n; ++i) (void)move(b.world, b.world.create(transform), {1, 2, 3}, s);
    for (int i = 0; i < 10; ++i) b.step();
    ecs::QueryDesc d;
    d.all = {ecs::type_id<TweenPosition>()};
    d.include_disabled = true;
    ecs::Query q(b.world, d);
    const std::size_t chunks = q.chunks().size();
    std::vector<double> per_round, skip, sweep;
    for (std::uint32_t r = 0; r < rounds; ++r) {
        std::int64_t t0 = platform::monotonic_ns();
        for (std::uint32_t k = 0; k < steps; ++k) b.step();
        per_round.push_back(static_cast<double>(platform::monotonic_ns() - t0) / steps);
        // the kernel alone on a step that only skips, then on a step of the sweep, where it checks every off row
        const auto kernel_ns = [&](bool sweep_step) {
            while ((b.world.tick() % kSweepEvery == 0) != sweep_step) b.world.advance_tick();
            const std::int64_t k0 = platform::monotonic_ns();
            for (std::uint32_t k = 0; k < steps; ++k)
                for (ecs::ChunkView& v : b.state.transform_query.chunks()) detail::transform_kernel(b.world, v, &b.state);
            return static_cast<double>(platform::monotonic_ns() - k0) / steps;
        };
        const double skipping = kernel_ns(false);
        skip.push_back(skipping);
        sweep.push_back(kernel_ns(true) - skipping);
    }
    const double c = chunks != 0 ? static_cast<double>(chunks) : 1.0;
    std::printf("window: %u ended tracks in %zu chunks, all off: %.1f ns per step; the transform kernel skips a chunk in %.2f ns and checks an off row in %.2f ns every eighth step\n", n,
                chunks, median(per_round), median(skip) / c, median(sweep) / static_cast<double>(n));
    jobs::stop();
    return 0;
}

int run_stage_load_a(std::uint32_t n, std::uint32_t workers, std::uint32_t steps, std::uint32_t rounds) {
    if (jobs::started()) jobs::stop();
    jobs::start(workers);
    Stage stage;
    auto rng = core::Rng::stream(1079, "tween-stage-bench", 0, 1);
    for (std::uint32_t i = 0; i < n; ++i) {
        StageSpec ss;
        ss.spec = endless(Ease::OutQuad, 1.0 + rng.uniform(), Loop::Yoyo);
        ss.point = Point::Frame;
        (void)stage.start_float(Writer::None, 0, 0.0f, static_cast<float>(i % 997) + 1.0f, ss);
    }
    const std::int64_t dt_ns = 16'666'667;
    const bool par = workers > 1;
    for (int i = 0; i < 5; ++i) (void)stage.step(Point::Frame, dt_ns, dt_ns, par);
    std::vector<double> per_round;
    for (std::uint32_t r = 0; r < rounds; ++r) {
        std::vector<double> per_step;
        per_step.reserve(steps);
        for (std::uint32_t s = 0; s < steps; ++s) {
            const std::int64_t t0 = platform::monotonic_ns();
            (void)stage.step(Point::Frame, dt_ns, dt_ns, par);
            per_step.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1e6);
        }
        per_round.push_back(median(per_step));
    }
    std::printf("load A-stage: %u stage float rows, %u worker(s): median %.4f ms per frame (rounds", n, workers, median(per_round));
    for (const double v : per_round) std::printf(" %.4f", v);
    std::printf(")\n");
    jobs::stop();
    return 0;
}

int cmd_bench(std::span<const std::string_view> a) {
    const std::string_view load = option(a, "--load", "all");
    std::uint32_t n = 100000, workers = 1, steps = 200, rounds = 3;
    if (const std::string_view s = option(a, "--entities"); !s.empty() && (!number(s, n) || n == 0)) { std::printf("--entities takes a count above 0\n"); return 2; }
    if (const std::string_view s = option(a, "--workers"); !s.empty() && !number(s, workers)) { std::printf("--workers takes a count (0: one per hardware thread)\n"); return 2; }
    if (const std::string_view s = option(a, "--steps"); !s.empty() && (!number(s, steps) || steps == 0)) { std::printf("--steps takes a count above 0\n"); return 2; }
    if (const std::string_view s = option(a, "--rounds"); !s.empty() && (!number(s, rounds) || rounds == 0)) { std::printf("--rounds takes a count above 0\n"); return 2; }
    const bool all = load == "all";
    if (!all && load != "A" && load != "A-stage" && load != "B" && load != "C" && load != "D" && load != "idle" && load != "window" && load != "write-set") {
        std::printf("--load is A, A-stage, B, C, D, idle, window, write-set or all\n");
        return 2;
    }
    const bool entities_given = !option(a, "--entities").empty();
    int rc = 0;
    auto keep = [&](int r) { if (rc == 0 && r != 0) rc = r; };
    if (all || load == "A-stage") keep(run_stage_load_a(n, workers, steps, rounds));
    if (all || load == "A") keep(run_load('A', n, workers, steps, rounds));
    if (all || load == "B") keep(run_load('B', n, workers, steps, rounds));
    if (all || load == "C") keep(run_load('C', n, workers, steps, rounds));
    if (all || load == "D") keep(run_load('D', entities_given ? n : 1000, 1, steps * 10, rounds));
    if (all || load == "idle") keep(run_idle(n, steps * 1000, rounds));
    if (all || load == "window") keep(run_window(n, steps, rounds));
    if (all || load == "write-set") keep(run_write_set(n, workers, steps, rounds));
    return rc;
}

int cmd_tween(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("tween")).c_str(), stdout); return 2; }
    const std::string_view sub = args[0];
    if (sub == "info") return cmd_info();
    if (sub == "eases") return cmd_eases(args.subspan(1));
    if (sub == "bench") return cmd_bench(args.subspan(1));
    std::printf("unknown tween command %s\n", std::string(sub).c_str());
    return 2;
}

}  // namespace
}  // namespace jage::tween

JAGE_COMMAND("tween", "tween", "the tween package: its systems and components, the 31 eases with their path, error and digest, and the bench of loads A to D, idle, the keep window and the Fields write set",
             "info | eases [--samples N] | bench [--load A|A-stage|B|C|D|idle|window|write-set|all] [--entities N] [--workers N] [--steps N] [--rounds N]", &jage::tween::cmd_tween, None,
             {.values = "samples load entities workers steps rounds"});
