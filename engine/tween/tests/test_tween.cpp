#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <tuple>
#include <vector>

#include "internal.hpp"
#include "pinned.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/rng.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"

#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace tw = jage::tween;
namespace e = jage::ecs;
namespace s = jage::schema;
namespace sim = jage::sim;
using jage::scene::Transform;

struct TweenTestBody {
    float speed = 0;
    double mass = 0;
    std::int32_t count = 0;
    bool lit = false;
    std::uint8_t level = 0;
    s::Color tint{};
    s::Vec3 velocity{};
    s::Quat spin{};
    std::int64_t big = 0;
};
JAGE_COMPONENT(TweenTestBody, 1) {
    b.internal();
    JAGE_FIELD(speed); JAGE_FIELD(mass); JAGE_FIELD(count); JAGE_FIELD(lit); JAGE_FIELD(level); JAGE_FIELD(tint); JAGE_FIELD(velocity); JAGE_FIELD(spin); JAGE_FIELD(big);
}
struct TweenLateBody {
    float value = 0;
};
JAGE_SCHEMA_TRAITS_NAMED(TweenLateBody, "TweenLateBody");

namespace {

struct Fixture {
    e::World w;
    sim::Simulation s{w, 30};
    e::Entity make(s::Vec3 at = {}) {
        const e::TypeId types[] = {e::type_id<Transform>(), e::type_id<TweenTestBody>()};
        const e::Entity x = w.create(types);
        w.get<Transform>(x)->position = at;
        return x;
    }
    const Transform& t(e::Entity x) const { return *w.get_read<Transform>(x); }
};

tw::Spec linear(double duration) {
    tw::Spec sp;
    sp.duration = duration;
    sp.ease = tw::Ease::Linear;
    return sp;
}

tw::Spec linear_ev(double duration) {
    tw::Spec sp = linear(duration);
    sp.record_events = true;
    return sp;
}

std::uint64_t errors() { return jage::core::diagnostic_counts().error; }

struct Seen {
    int started = 0, loops = 0, completed = 0, killed = 0, rewound = 0;
    std::uint32_t last_serial = 0;
};
Seen events_now(e::World& w) {
    Seen out;
    tw::EventReader r(w);
    r.each([&](const tw::Event& ev) {
        out.last_serial = ev.handle.serial;
        switch (ev.kind) {
            case tw::TweenEventKind::Started: ++out.started; break;
            case tw::TweenEventKind::LoopDone: ++out.loops; break;
            case tw::TweenEventKind::Completed: ++out.completed; break;
            case tw::TweenEventKind::Killed: ++out.killed; break;
            case tw::TweenEventKind::Rewound: ++out.rewound; break;
        }
    });
    return out;
}

bool same(s::Vec3 a, s::Vec3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; }
bool near3(s::Vec3 a, s::Vec3 b, float eps) { return std::fabs(a.x - b.x) <= eps && std::fabs(a.y - b.y) <= eps && std::fabs(a.z - b.z) <= eps; }
double quat_angle(s::Quat a, s::Quat b) {
    const double ax = static_cast<double>(a.x), ay = static_cast<double>(a.y), az = static_cast<double>(a.z), aw = static_cast<double>(a.w);
    const double bx = static_cast<double>(b.x), by = static_cast<double>(b.y), bz = static_cast<double>(b.z), bw = static_cast<double>(b.w);
    const double na = std::sqrt(ax * ax + ay * ay + az * az + aw * aw);
    const double nb = std::sqrt(bx * bx + by * by + bz * bz + bw * bw);
    if (!(na > 0) || !(nb > 0)) return 3.14159265358979323846;
    const double uax = ax / na, uay = ay / na, uaz = az / na, uaw = aw / na;
    double ubx = bx / nb, uby = by / nb, ubz = bz / nb, ubw = bw / nb;
    if (uax * ubx + uay * uby + uaz * ubz + uaw * ubw < 0) { ubx = -ubx; uby = -uby; ubz = -ubz; ubw = -ubw; }
    const double dx = uax - ubx, dy = uay - uby, dz = uaz - ubz, dw = uaw - ubw;
    const double sx = uax + ubx, sy = uay + uby, sz = uaz + ubz, sw = uaw + ubw;
    return 4.0 * std::atan2(std::sqrt(dx * dx + dy * dy + dz * dz + dw * dw), std::sqrt(sx * sx + sy * sy + sz * sz + sw * sw));
}

}  // namespace

// --- clock ---------------------------------------------------------------------------------------------------------------

// A 1 s loop after 30 days of 30 Hz steps stands at n times the step exactly; the kernel's hour equals the closed form.
JAGE_TEST(clock, a_one_second_loop_after_thirty_days_stands_at_n_steps_exactly) {
    tw::TweenClock c;
    tw::TweenSpec cs;
    cs.duration = 1;
    c.loops = -1;
    tw::detail::resolve_step(c, cs, 30);
    const std::uint64_t n = jage::test::sanitized() ? 30ull * 86400ull : 30ull * 86400ull * 30ull;
    for (std::uint64_t k = 0; k < n; ++k) (void)tw::detail::advance(c);
    const jage::core::Mul128 f = jage::core::mul128(c.per_step.fraction, n);
    JAGE_CHECK(c.per_step.loops == 0);
    JAGE_CHECK(c.phase.fraction == f.lo);
    JAGE_CHECK(static_cast<std::uint64_t>(c.phase.loops) == f.hi);
    JAGE_CHECK(c.phase.loops == static_cast<std::int64_t>(n / 30));
    Fixture fx;
    const e::Entity x = fx.make();
    tw::Spec sp = linear(1);
    sp.loops = -1;
    const tw::Handle h = tw::move(fx.w, x, {1, 0, 0}, sp);
    fx.s.run(108000);
    jage::core::LoopTime ph;
    JAGE_CHECK(tw::phase(fx.w, h, ph));
    const jage::core::Mul128 g = jage::core::mul128(c.per_step.fraction, 108000);
    JAGE_CHECK(ph.loops == 3600 && ph.fraction == g.lo && g.hi == 3600);
}

// The kernels' inline step equals the full step wherever it takes the clock and leaves the clock alone where it does not.
JAGE_TEST(clock, the_inline_step_equals_the_full_step) {
    namespace d = tw::detail;
    auto rng = jage::core::Rng::stream(9, "tween-inline", 0, 0);
    std::size_t steps = 0, taken = 0, equal = 0;
    for (int i = 0; i < 2000; ++i) {
        tw::TweenClock c{};
        tw::TweenSpec cs{};
        cs.duration = static_cast<float>(0.05 + rng.uniform() * 2.0);
        c.loops = rng.chance(0.3) ? -1 : static_cast<std::int32_t>(1 + rng.below(3));
        c.loop = static_cast<std::uint8_t>(rng.below(3));
        const bool back = c.loops > 0 && rng.chance(0.2);
        cs.delay = !back && rng.chance(0.3) ? static_cast<float>(rng.uniform() * 0.5) : 0.0f;
        cs.own_time_scale = d::to_scale(back ? -(0.5 + rng.uniform()) : rng.chance(0.05) ? 0.0 : 0.25 + rng.uniform() * 2.0);
        cs.time_scale = cs.own_time_scale;
        if (rng.chance(0.8)) d::resolve_step(c, cs, 30);
        else d::rescale(c, cs);
        c.phase = d::play_start(c, cs);
        tw::TweenClock a = c, b = c;
        const auto full_step = [&](tw::TweenClock& k) {
            if (k.step_hz != 30) d::refresh_step(k, cs, 30);
            return d::advance(k);
        };
        for (int k = 0; k < 120; ++k) {
            ++steps;
            const d::Advance full = full_step(a);
            bool ok = true;
            if (d::inside_loop(b, 30)) {
                ++taken;
                ok = full.write && !full.started && !full.loop_done && !full.completed && !full.rewound;
            } else {
                const d::Advance slow = full_step(b);
                ok = slow.write == full.write && slow.started == full.started && slow.loop_done == full.loop_done && slow.completed == full.completed &&
                     slow.rewound == full.rewound && slow.loop == full.loop;
            }
            equal += ok && a.phase.loops == b.phase.loops && a.phase.fraction == b.phase.fraction && a.step_hz == b.step_hz ? 1u : 0u;
            if (full.completed || full.rewound) break;
        }
    }
    JAGE_CHECK(equal == steps && taken > steps / 2);
}

// A duration of a whole number of base steps ends on its last step: 1 s in 30, 0.1 s in 3, 0.5 s in 15.
JAGE_TEST(clock, a_whole_number_of_steps_ends_on_its_last_step) {
    for (const double d : {1.0, 0.1, 0.5, 2.0 / 3.0}) {
        Fixture fx;
        const e::Entity x = fx.make();
        const tw::Handle h = tw::move(fx.w, x, {4, 5, 6}, linear_ev(d));
        const auto steps = static_cast<std::uint64_t>(std::llround(d * 30.0));
        fx.s.run(steps - 1);
        JAGE_CHECK(tw::alive(fx.w, h));
        fx.s.run(1);
        JAGE_CHECK(!tw::alive(fx.w, h));
        JAGE_CHECK(same(fx.t(x).position, {4, 5, 6}));
        JAGE_CHECK(events_now(fx.w).completed == 1);
    }
}

JAGE_TEST(clock, time_scales_scale_the_step_exactly) {
    const jage::core::LoopTime step{0, 0x8000000000000000ull};
    const jage::core::LoopStep half = tw::detail::scaled_step(step, tw::kTimeScaleOne / 2);
    JAGE_CHECK(half.whole == 0 && half.fraction == 0x4000000000000000ull);
    const jage::core::LoopStep twice = tw::detail::scaled_step(step, tw::kTimeScaleOne * 2);
    JAGE_CHECK(twice.whole == 1 && twice.fraction == 0);
    const jage::core::LoopStep back = tw::detail::scaled_step(step, -tw::kTimeScaleOne);
    JAGE_CHECK(jage::core::advanced(jage::core::LoopTime{3, 0x8000000000000000ull}, back) == (jage::core::LoopTime{3, 0}));
    JAGE_CHECK(tw::detail::combine_scales(tw::detail::to_scale(0.5), tw::detail::to_scale(3.0)) == tw::detail::to_scale(1.5));
    JAGE_CHECK(tw::detail::scaled_step(step, 0).whole == 0 && tw::detail::scaled_step(step, 0).fraction == 0);
}

// --- layout --------------------------------------------------------------------------------------------------------------

JAGE_TEST(layout, hot_clock_is_48_bytes_or_fewer_and_lanes_match_split_sizes) {
    std::printf("sizes: TweenClock %zu B, TweenSpec %zu B, TweenPosition %zu + %zu B, TweenRotation %zu + %zu B, TweenScale %zu + %zu B, TweenChannels %zu + %zu B, TweenFieldTrack %zu B, TweenFields %zu + %zu B\n",
                sizeof(tw::TweenClock), sizeof(tw::TweenSpec), sizeof(tw::TweenPosition), sizeof(tw::TweenPositionSpec),
                sizeof(tw::TweenRotation), sizeof(tw::TweenRotationSpec), sizeof(tw::TweenScale), sizeof(tw::TweenScaleSpec),
                sizeof(tw::TweenChannels), sizeof(tw::TweenChannelSpecs),
                sizeof(tw::TweenFieldTrack), sizeof(tw::TweenFields), sizeof(tw::TweenFieldSpecs));
    JAGE_CHECK(sizeof(tw::TweenClock) <= 48);
    JAGE_CHECK(sizeof(tw::TweenClock) == 48);
    JAGE_CHECK(sizeof(tw::TweenSpec) == 48);
    JAGE_CHECK(sizeof(tw::TweenPosition) == 72 && sizeof(tw::TweenPositionSpec) == 48);
    JAGE_CHECK(sizeof(tw::TweenRotation) == 96 && sizeof(tw::TweenRotationSpec) == 48);
    JAGE_CHECK(sizeof(tw::TweenScale) == 72 && sizeof(tw::TweenScaleSpec) == 48);
    JAGE_CHECK(sizeof(tw::TweenChannelTrack) == 104 && sizeof(tw::TweenChannels) == 224 && sizeof(tw::TweenChannelSpecs) == 112);
    JAGE_CHECK(sizeof(tw::TweenFieldTrack) == 128);
    JAGE_CHECK(sizeof(tw::TweenFields) == 272 && sizeof(tw::TweenFieldSpecs) == 112);
}

// While forward clocks stay inside their loop (sweep steps included), the kernels advance hot columns and leave cold spec columns untouched.
JAGE_TEST(layout, cold_spec_columns_stay_untouched_while_forward_clocks_stay_inside_loop) {
    Fixture fx;
    const e::Entity x = fx.make();
    const tw::Spec sp = linear(1.0);
    const tw::Handle hp = tw::move(fx.w, x, {30, 0, 0}, sp);
    const tw::Handle hr = tw::rotate_euler(fx.w, x, {0, 90, 0}, sp);
    const tw::Handle hs = tw::scale(fx.w, x, {4, 4, 4}, sp);
    const tw::Handle hf = tw::field(fx.w, x, tw::bind(&TweenTestBody::speed), tw::value(30), sp);
    JAGE_CHECK(hp.valid() && hr.valid() && hs.valid() && hf.valid());
    e::QueryDesc qd;
    qd.all = {e::type_id<tw::TweenPosition>(), e::type_id<tw::TweenRotation>(), e::type_id<tw::TweenScale>(), e::type_id<tw::TweenFields>()};
    qd.include_disabled = true;
    e::Query q(fx.w, qd);
    auto versions = [&](std::uint32_t& pos, std::uint32_t& pos_s, std::uint32_t& rot, std::uint32_t& rot_s,
                        std::uint32_t& scl, std::uint32_t& scl_s, std::uint32_t& fld, std::uint32_t& fld_s) {
        const auto chunks = q.chunks();
        JAGE_CHECK(chunks.size() == 1);
        const e::ChunkView& v = chunks[0];
        pos = v.change_version(e::type_id<tw::TweenPosition>());
        pos_s = v.change_version(e::type_id<tw::TweenPositionSpec>());
        rot = v.change_version(e::type_id<tw::TweenRotation>());
        rot_s = v.change_version(e::type_id<tw::TweenRotationSpec>());
        scl = v.change_version(e::type_id<tw::TweenScale>());
        scl_s = v.change_version(e::type_id<tw::TweenScaleSpec>());
        fld = v.change_version(e::type_id<tw::TweenFields>());
        fld_s = v.change_version(e::type_id<tw::TweenFieldSpecs>());
    };
    fx.s.run(1);
    std::uint32_t p0 = 0, ps0 = 0, r0 = 0, rs0 = 0, sc0 = 0, scs0 = 0, f0 = 0, fs0 = 0;
    versions(p0, ps0, r0, rs0, sc0, scs0, f0, fs0);
    // 20 inside-loop steps cover sweep steps 8 and 16 without crossing the 30-step loop end
    fx.s.run(20);
    std::uint32_t p1 = 0, ps1 = 0, r1 = 0, rs1 = 0, sc1 = 0, scs1 = 0, f1 = 0, fs1 = 0;
    versions(p1, ps1, r1, rs1, sc1, scs1, f1, fs1);
    JAGE_CHECK(p1 == fx.w.tick() && r1 == fx.w.tick() && sc1 == fx.w.tick() && f1 == fx.w.tick());
    JAGE_CHECK(ps1 == ps0 && rs1 == rs0 && scs1 == scs0 && fs1 == fs0);
    JAGE_CHECK(near3(fx.t(x).position, {21, 0, 0}, 1e-4f));
    JAGE_CHECK(std::fabs(fx.w.get_read<TweenTestBody>(x)->speed - 21.0f) < 1e-4f);
    // completion touches cold specs to record off_since, and sweep removes both hot tracks and cold specs together
    fx.s.run(9);
    std::uint32_t p2 = 0, ps2 = 0, r2 = 0, rs2 = 0, sc2 = 0, scs2 = 0, f2 = 0, fs2 = 0;
    versions(p2, ps2, r2, rs2, sc2, scs2, f2, fs2);
    JAGE_CHECK(ps2 == fx.w.tick() && rs2 == fx.w.tick() && scs2 == fx.w.tick() && fs2 == fx.w.tick());
    JAGE_CHECK(!tw::alive(fx.w, hp) && !tw::alive(fx.w, hr) && !tw::alive(fx.w, hs) && !tw::alive(fx.w, hf));
    fx.s.run(tw::kDefaultKeepSteps + 2 * tw::kSweepEvery);
    JAGE_CHECK(!fx.w.has<tw::TweenPosition>(x) && !fx.w.has<tw::TweenPositionSpec>(x));
    JAGE_CHECK(!fx.w.has<tw::TweenRotation>(x) && !fx.w.has<tw::TweenRotationSpec>(x));
    JAGE_CHECK(!fx.w.has<tw::TweenScale>(x) && !fx.w.has<tw::TweenScaleSpec>(x));
    JAGE_CHECK(!fx.w.has<tw::TweenFields>(x) && !fx.w.has<tw::TweenFieldSpecs>(x));
}

// --- events --------------------------------------------------------------------------------------------------------------

// 100,000 unwatched tracks produce 0 list entries and write nothing to TweenEvents.
JAGE_TEST(events, one_hundred_thousand_unwatched_tracks_write_no_events) {
    constexpr int kCount = 100000;
    e::World w;
    sim::Simulation s(w, 30);
    const e::TypeId types[] = {e::type_id<Transform>()};
    tw::Spec sp = linear(0.5);
    sp.loops = -1;
    sp.loop = tw::Loop::Yoyo;
    for (int i = 0; i < kCount; ++i) {
        const e::Entity x = w.create(types);
        sp.duration = 0.2 + static_cast<double>(i % 17) * 0.05;
        (void)tw::move(w, x, {10, 0, 0}, sp);
    }
    e::QueryDesc qd;
    qd.all = {e::type_id<tw::TweenEvents>()};
    qd.include_disabled = true;
    e::Query evq(w, qd);
    std::vector<tw::EventEntry> list;
    std::size_t total_list = 0;
    for (int step = 0; step < 20; ++step) {
        s.run(1);
        tw::take_events(w, list);
        total_list += list.size();
    }
    const std::size_t ev_entities = evq.entity_count();
    const Seen seen = events_now(w);
    std::printf("unwatched 100k: list=%zu, TweenEvents entities=%zu, reader loops=%d completed=%d\n", total_list, ev_entities, seen.loops, seen.completed);
    JAGE_CHECK(total_list == 0);
    JAGE_CHECK(ev_entities == 0);
    JAGE_CHECK(seen.loops == 0 && seen.completed == 0);
}

// The per-world ordered event list has the exact same order on 1, 2, 4, 8, all workers and inline.
JAGE_TEST(events, ordered_list_is_equal_on_every_worker_count) {
    auto run_for = [](unsigned workers, e::PhaseExecution mode) {
        if (jage::jobs::started()) jage::jobs::stop();
        jage::jobs::start(workers);
        e::World w;
        w.set_phase_execution(mode);
        sim::Simulation s(w, 30);
        const e::TypeId types[] = {e::type_id<Transform>(), e::type_id<TweenTestBody>()};
        std::vector<e::Entity> xs;
        for (int i = 0; i < 600; ++i) xs.push_back(w.create(types));
        for (int i = 0; i < 600; ++i) {
            tw::Spec sp = linear(0.1 + static_cast<double>(i % 7) * 0.05);
            sp.loops = i % 3 == 0 ? -1 : 2;
            sp.delay = i % 5 == 0 ? 0.1 : 0.0;
            sp.watched = true;
            const e::Entity x = xs[static_cast<std::size_t>(i)];
            (void)tw::move(w, x, {static_cast<float>(i), 1, 0}, sp);
            if (i % 2 == 0) (void)tw::rotate_euler(w, x, {0, 90, 0}, sp);
            if (i % 3 == 0) (void)tw::scale(w, x, {2, 2, 2}, sp);
            if (i % 4 == 0) {
                (void)tw::field(w, x, tw::bind(&TweenTestBody::speed), tw::value(5), sp);
                (void)tw::field(w, x, tw::bind(&TweenTestBody::mass), tw::value(9), sp);
            }
        }
        std::vector<tw::EventEntry> all, batch;
        for (int step = 0; step < 30; ++step) {
            if (step == 10) (void)tw::control_all(w, tw::Filter{tw::Filter::By::Entity, xs[5].id()}, tw::Control::Kill);
            s.run(1);
            tw::take_events(w, batch);
            for (std::size_t j = 1; j < batch.size(); ++j) {
                const tw::EventEntry& a = batch[j - 1];
                const tw::EventEntry& b = batch[j];
                const std::uint64_t aid = a.entity.id(), bid = b.entity.id();
                const bool ordered =
                    std::tie(a.step, aid, a.lane, a.slot, a.kind) <=
                    std::tie(b.step, bid, b.lane, b.slot, b.kind);
                JAGE_CHECK(ordered);
            }
            all.insert(all.end(), batch.begin(), batch.end());
        }
        jage::jobs::stop();
        return all;
    };
    const std::vector<tw::EventEntry> ref = run_for(1, e::PhaseExecution::Inline);
    JAGE_CHECK(ref.size() > 500);
    for (const unsigned workers : {1u, 2u, 4u, 8u, 72u, 0u}) {
        const std::vector<tw::EventEntry> got = run_for(workers, e::PhaseExecution::Parallel);
        JAGE_CHECK(got.size() == ref.size());
        std::size_t equal = 0;
        for (std::size_t i = 0; i < std::min(got.size(), ref.size()); ++i) {
            const tw::EventEntry& a = ref[i];
            const tw::EventEntry& b = got[i];
            equal += a.step == b.step && a.entity.id() == b.entity.id() && a.lane == b.lane && a.slot == b.slot &&
                     a.kind == b.kind && a.loop == b.loop && a.handle.serial == b.handle.serial ? 1u : 0u;
        }
        JAGE_CHECK(equal == ref.size());
    }
}

// A watch attached after the start reports the next event and none before.
JAGE_TEST(events, watch_attached_after_start_reports_next_event_and_none_before) {
    Fixture fx;
    const e::Entity x = fx.make();
    tw::Spec sp = linear(0.1);  // 3 steps per loop
    sp.loops = 6;
    const tw::Handle h = tw::move(fx.w, x, {3, 0, 0}, sp);
    JAGE_CHECK(h.valid() && !fx.w.has<tw::TweenEvents>(x));
    std::vector<tw::EventEntry> list;
    fx.s.run(10);  // loops 1, 2, 3 have already passed while unwatched
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.empty() && !fx.w.has<tw::TweenEvents>(x));
    JAGE_CHECK(tw::watch(fx.w, h));
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.empty());
    fx.s.run(2);  // step 12 crosses loop 4
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.size() == 1 && list[0].kind == tw::TweenEventKind::LoopDone && list[0].loop == 4 && list[0].handle == h && list[0].step == fx.w.tick());
    JAGE_CHECK(!fx.w.has<tw::TweenEvents>(x));
    fx.s.run(6);  // step 15 loop 5, step 18 completed
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.size() == 2 && list[0].kind == tw::TweenEventKind::LoopDone && list[0].loop == 5 &&
               list[1].kind == tw::TweenEventKind::Completed && list[1].handle == h);
    JAGE_CHECK(!tw::watch(fx.w, h));  // dead handle -> false, no error
    // queued start watched before drain
    tw::StartRecord rec;
    rec.entity = x;
    rec.op = tw::StartOp::Move;
    rec.to = tw::value(9, 0, 0);
    rec.spec = linear(0.1);
    const tw::Handle qh = tw::enqueue(fx.w, rec);
    JAGE_CHECK(tw::watch(fx.w, qh));
    fx.s.run(3);
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.size() == 1 && list[0].kind == tw::TweenEventKind::Completed && list[0].handle == qh);
    // foreign-world handle refused with one error
    Fixture other;
    const e::Entity y = other.make();
    const tw::Handle oh = tw::move(other.w, y, {1, 0, 0}, linear(1));
    const std::uint64_t n = errors();
    JAGE_CHECK(!tw::watch(fx.w, oh) && errors() == n + 1);
}

// A loop event at offset 0 fires once per loop over 100 loops (exact integer-step boundaries included).
JAGE_TEST(events, loop_event_at_offset_zero_fires_once_per_loop_over_one_hundred_loops) {
    for (const int steps_per_loop : {1, 16, 30}) {
        Fixture fx;
        const e::Entity x = fx.make();
        tw::Spec sp = linear(static_cast<double>(steps_per_loop) / 30.0);
        sp.loops = -1;
        sp.watched = true;
        const tw::Handle h = tw::move(fx.w, x, {10, 0, 0}, sp);
        JAGE_CHECK(h.valid());
        std::vector<tw::EventEntry> list;
        int fired = 0;
        bool exact_sequence = true;
        for (int step = 1; step <= 100 * steps_per_loop; ++step) {
            fx.s.run(1);
            tw::take_events(fx.w, list);
            const bool boundary = step % steps_per_loop == 0;
            if (boundary) {
                ++fired;
                exact_sequence = exact_sequence && list.size() == 1 && list[0].kind == tw::TweenEventKind::LoopDone &&
                                 list[0].loop == fired && list[0].handle == h;
            } else {
                exact_sequence = exact_sequence && list.empty();
            }
        }
        JAGE_CHECK(fired == 100 && exact_sequence);
    }
}

// A kill reports OnKill (TweenEventKind::Killed) exactly once (explicit Kill, second Kill, replacement, removed Transform, unwatched).
JAGE_TEST(events, kill_reports_on_kill_once) {
    Fixture fx;
    const e::Entity a = fx.make(), b = fx.make(), c = fx.make(), u = fx.make();
    tw::Spec ws = linear(1);
    ws.watched = true;
    const tw::Handle ha = tw::move(fx.w, a, {10, 0, 0}, ws);
    const tw::Handle hb = tw::move(fx.w, b, {10, 0, 0}, ws);
    const tw::Handle hc = tw::move(fx.w, c, {10, 0, 0}, ws);
    const tw::Handle hu = tw::move(fx.w, u, {10, 0, 0}, linear(1));  // unwatched
    fx.s.run(2);
    std::vector<tw::EventEntry> list;
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.empty());
    // explicit kill + repeated kill -> exactly once
    JAGE_CHECK(tw::control(fx.w, ha, tw::Control::Kill));
    JAGE_CHECK(!tw::control(fx.w, ha, tw::Control::Kill));
    // replacement by unwatched start -> old watched track emits Killed once
    (void)tw::move(fx.w, b, {20, 0, 0}, linear(1));
    // unwatched kill -> emits nothing
    JAGE_CHECK(tw::control(fx.w, hu, tw::Control::Kill));
    // removed Transform kills watched track during the step -> emits Killed once
    fx.w.remove(c, e::type_id<Transform>());
    fx.s.run(1);
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.size() == 3);
    int ka = 0, kb = 0, kc = 0;
    for (const tw::EventEntry& ev : list) {
        JAGE_CHECK(ev.kind == tw::TweenEventKind::Killed);
        if (ev.handle == ha) ++ka;
        if (ev.handle == hb) ++kb;
        if (ev.handle == hc) ++kc;
    }
    JAGE_CHECK(ka == 1 && kb == 1 && kc == 1);
    // consumed and cleared: second read and another step produce nothing
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.empty());
    fx.s.run(1);
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.empty());
}

// Watched events recorded before a Simulation attaches or before it leaves survive both boundaries.
JAGE_TEST(events, watched_events_survive_a_simulation_attaching_and_leaving) {
    e::World w;
    const e::TypeId types[] = {e::type_id<Transform>()};
    const e::Entity x = w.create(types);
    tw::Spec zero = linear(0);
    zero.watched = true;
    const tw::Handle hz = tw::move(w, x, {1, 0, 0}, zero);
    JAGE_CHECK(hz.valid());
    std::vector<tw::EventEntry> list;
    {
        sim::Simulation s(w, 30);
        tw::take_events(w, list);
        JAGE_CHECK(list.size() == 1 && list[0].kind == tw::TweenEventKind::Completed && list[0].handle == hz);
        tw::Spec run = linear(1);
        run.watched = true;
        const tw::Handle hk = tw::move(w, x, {5, 0, 0}, run);
        JAGE_CHECK(hk.valid());
        s.run(1);
        JAGE_CHECK(tw::control(w, hk, tw::Control::Kill));
    }
    tw::take_events(w, list);
    JAGE_CHECK(list.size() == 1 && list[0].kind == tw::TweenEventKind::Killed);
}

// Resimulated Predicted steps after a snapshot restore add no duplicate entries to the watched list; forward steps resume.
JAGE_TEST(events, a_resimulated_step_adds_no_list_entries) {
    Fixture fx;
    const e::Entity x = fx.make();
    tw::Spec sp = linear(0.1);  // 3 steps per loop at 30 Hz
    sp.loops = -1;
    sp.watched = true;
    const tw::Handle h = tw::move(fx.w, x, {10, 0, 0}, sp);
    JAGE_CHECK(h.valid());
    fx.s.run(2);
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(sim::capture(fx.s, nullptr, bytes, error));
    fx.s.run(2);
    std::vector<tw::EventEntry> list;
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.size() == 1 && list[0].kind == tw::TweenEventKind::LoopDone && list[0].loop == 1 && list[0].handle == h);
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (snap == nullptr) return;
    JAGE_CHECK(sim::restore(snap, fx.s, nullptr, error));
    fx.s.predict(3);
    fx.s.predict(4);
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.empty());
    fx.s.run(1);
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.empty());
    fx.s.run(1);
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.size() == 1 && list[0].kind == tw::TweenEventKind::LoopDone && list[0].loop == 2 && list[0].handle == h);
}

// Restoring a snapshot into the same Simulation without predict() (save load or editor scrub) still records watched entries.
JAGE_TEST(events, a_save_load_and_a_scrub_fire_their_watched_entries) {
    Fixture fx;
    const e::Entity x = fx.make();
    tw::Spec sp = linear(0.1);  // 3 steps per loop at 30 Hz
    sp.loops = -1;
    sp.watched = true;
    const tw::Handle h = tw::move(fx.w, x, {10, 0, 0}, sp);
    JAGE_CHECK(h.valid());
    fx.s.run(2);
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(sim::capture(fx.s, nullptr, bytes, error));
    fx.s.run(2);  // crosses step 3 -> LoopDone(1)
    std::vector<tw::EventEntry> list;
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.size() == 1 && list[0].kind == tw::TweenEventKind::LoopDone && list[0].loop == 1 && list[0].handle == h);

    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (snap == nullptr) return;
    // Save-load style restore into the same Simulation: stepping across step 3 fires LoopDone(1) again.
    JAGE_CHECK(sim::restore(snap, fx.s, nullptr, error));
    fx.s.run(2);
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.size() == 1 && list[0].kind == tw::TweenEventKind::LoopDone && list[0].loop == 1 && list[0].handle == h);

    // Editor-scrub style restore into the same Simulation: stepping across step 3 fires LoopDone(1) again.
    JAGE_CHECK(sim::restore(snap, fx.s, nullptr, error));
    fx.s.run(2);
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.size() == 1 && list[0].kind == tw::TweenEventKind::LoopDone && list[0].loop == 1 && list[0].handle == h);
}

// Restoring a snapshot then calling predict() adds zero watched entries; stepping forward across the next boundary adds one.
JAGE_TEST(events, a_prediction_adds_no_duplicate_watched_entries) {
    Fixture fx;
    const e::Entity x = fx.make();
    tw::Spec sp = linear(0.1);  // 3 steps per loop at 30 Hz
    sp.loops = -1;
    sp.watched = true;
    const tw::Handle h = tw::move(fx.w, x, {10, 0, 0}, sp);
    JAGE_CHECK(h.valid());
    fx.s.run(2);
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(sim::capture(fx.s, nullptr, bytes, error));
    fx.s.run(2);
    std::vector<tw::EventEntry> list;
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.size() == 1 && list[0].kind == tw::TweenEventKind::LoopDone && list[0].loop == 1 && list[0].handle == h);

    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (snap == nullptr) return;
    JAGE_CHECK(sim::restore(snap, fx.s, nullptr, error));
    fx.s.predict(3);
    fx.s.predict(4);
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.empty());
    fx.s.run(2);  // step 5, then step 6 -> LoopDone(2)
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.size() == 1 && list[0].kind == tw::TweenEventKind::LoopDone && list[0].loop == 2 && list[0].handle == h);
}

// A watch recorded from a chunk job reports the next event, and late record_events adds TweenEvents for EventReader.
JAGE_TEST(events, watch_from_chunk_job_and_late_record_events) {
    Fixture fx;
    const e::Entity x = fx.make(), y = fx.make();
    tw::Spec sp = linear(0.2);  // 6 steps per loop
    sp.loops = 2;
    const tw::Handle hx = tw::move(fx.w, x, {6, 0, 0}, sp);
    const tw::Handle hy = tw::move(fx.w, y, {6, 0, 0}, sp);
    JAGE_CHECK(hx.valid() && hy.valid() && !fx.w.has<tw::TweenEvents>(x) && !fx.w.has<tw::TweenEvents>(y));
    struct WatchCtx { tw::Handle h; bool done = false; };
    WatchCtx ctx{hx, false};
    e::QueryDesc qd;
    qd.all = {e::type_id<Transform>()};
    e::Query q(fx.w, qd);
    e::SystemDesc job;
    job.name = "test.watch-job";
    job.query = &q;
    job.fn = [](e::World& w, e::ChunkView&, void* user) {
        auto& c = *static_cast<WatchCtx*>(user);
        if (!c.done) { c.done = true; tw::watch(w.commands(), c.h); }
    };
    job.user = &ctx;
    fx.s.run(1);
    e::SystemDesc sys[] = {std::move(job)};
    e::run_systems(fx.w, sys);
    fx.w.playback();
    JAGE_CHECK(tw::record_events(fx.w, hy) && fx.w.has<tw::TweenEvents>(y) && !fx.w.has<tw::TweenEvents>(x));
    fx.s.run(5);  // step 6 crosses loop 1
    std::vector<tw::EventEntry> list;
    tw::take_events(fx.w, list);
    JAGE_CHECK(list.size() == 1 && list[0].kind == tw::TweenEventKind::LoopDone && list[0].loop == 1 && list[0].handle == hx);
    const Seen seen = events_now(fx.w);
    JAGE_CHECK(seen.loops == 1 && seen.last_serial == hy.serial);
}

// --- eases ---------------------------------------------------------------------------------------------------------------

// The table's bytes and 1 000 000 evaluations of each ease are pinned: the same bits on every platform.
JAGE_TEST(eases, the_table_and_every_ease_match_their_pinned_digests) {
    JAGE_CHECK(tw::ease_table_digest() == tw::detail::kPinnedTableDigest);
    for (std::uint16_t i = 0; i < tw::kEaseCount; ++i) {
        const std::uint64_t d = tw::evaluation_digest(static_cast<tw::Ease>(i), tw::detail::kPinnedSamples);
        if (d != tw::detail::kPinnedEvaluationDigests[i]) std::printf("ease %s digest %016llx\n", std::string(tw::ease_name(static_cast<tw::Ease>(i))).c_str(), static_cast<unsigned long long>(d));
        JAGE_CHECK(d == tw::detail::kPinnedEvaluationDigests[i]);
    }
}

// Every ease stays within 6e-7 of its closed form (the table) or 5e-8 (Circ and Bounce), exact at both ends.
JAGE_TEST(eases, every_ease_stays_within_its_bound_and_ends_exactly) {
    for (std::uint16_t i = 0; i < tw::kEaseCount; ++i) {
        const auto ease = static_cast<tw::Ease>(i);
        double worst = 0;
        for (std::uint32_t k = 1; k < 200000; ++k) {
            const double t = static_cast<double>(k) / 200000.0;
            worst = std::max(worst, std::fabs(static_cast<double>(tw::evaluate(ease, t)) - tw::reference(ease, t)));
        }
        JAGE_CHECK(worst <= (tw::ease_is_closed_form(ease) ? 5e-8 : 6e-7));
        JAGE_CHECK(tw::evaluate(ease, 0) == 0.0f && tw::evaluate(ease, 1) == 1.0f && tw::evaluate(ease, std::nan("")) == 0.0f);
        tw::Ease back = tw::Ease::Linear;
        JAGE_CHECK(tw::parse_ease(tw::ease_name(ease), back) && back == ease);
    }
    JAGE_CHECK(tw::ease_is_closed_form(tw::Ease::InOutCirc) && tw::ease_is_closed_form(tw::Ease::OutBounce) && !tw::ease_is_closed_form(tw::Ease::OutElastic));
}

// Values from the standard formulas, independent of the code's own closed forms.
JAGE_TEST(eases, known_values_of_the_standard_curves) {
    struct Known { tw::Ease ease; double t, value; };
    const Known known[] = {
        {tw::Ease::InQuad, 0.5, 0.25}, {tw::Ease::OutQuad, 0.5, 0.75}, {tw::Ease::InOutQuad, 0.75, 0.875},
        {tw::Ease::InCubic, 0.25, 0.015625}, {tw::Ease::InCubic, 0.75, 0.421875},
        {tw::Ease::OutCubic, 0.5, 0.875}, {tw::Ease::InOutCubic, 0.25, 0.0625},
        {tw::Ease::InQuart, 0.5, 0.0625},
        {tw::Ease::OutQuart, 0.25, 0.68359375}, {tw::Ease::OutQuart, 0.75, 0.99609375},
        {tw::Ease::InOutQuart, 0.25, 0.03125}, {tw::Ease::InOutQuart, 0.75, 0.96875},
        {tw::Ease::InQuint, 0.25, 0.0009765625}, {tw::Ease::InQuint, 0.75, 0.2373046875},
        {tw::Ease::OutQuint, 0.5, 0.96875},
        {tw::Ease::InOutQuint, 0.25, 0.015625}, {tw::Ease::InOutQuint, 0.75, 0.984375},
        {tw::Ease::InSine, 0.5, 0.2928932188134524}, {tw::Ease::OutSine, 0.5, 0.7071067811865476},
        {tw::Ease::InOutSine, 0.25, 0.14644660940672621}, {tw::Ease::InOutSine, 0.75, 0.85355339059327373},
        {tw::Ease::InExpo, 0.5, 0.03125}, {tw::Ease::OutExpo, 0.5, 0.96875},
        {tw::Ease::InOutExpo, 0.25, 0.015625}, {tw::Ease::InOutExpo, 0.75, 0.984375},
        {tw::Ease::InCirc, 0.5, 0.1339745962155614}, {tw::Ease::OutCirc, 0.5, 0.8660254037844386},
        {tw::Ease::InOutCirc, 0.25, 0.066987298107780702}, {tw::Ease::InOutCirc, 0.75, 0.9330127018922193},
        {tw::Ease::InBack, 0.5, -0.0876975},
        {tw::Ease::OutBack, 0.25, 0.8174096875000002}, {tw::Ease::OutBack, 0.75, 1.0641365625000001},
        {tw::Ease::InOutBack, 0.25, -0.099681843749999999}, {tw::Ease::InOutBack, 0.75, 1.09968184375},
        {tw::Ease::InElastic, 0.25, -0.0055242717280199029}, {tw::Ease::InElastic, 0.75, 0.088388347648318322},
        {tw::Ease::OutElastic, 0.25, 0.91161165235168162}, {tw::Ease::OutElastic, 0.5, 1.015625}, {tw::Ease::OutElastic, 0.75, 1.0055242717280199},
        {tw::Ease::InOutElastic, 0.25, 0.011969444423734044}, {tw::Ease::InOutElastic, 0.75, 0.98803055557626596},
        {tw::Ease::InBounce, 0.5, 0.234375}, {tw::Ease::OutBounce, 0.2, 0.3025}, {tw::Ease::OutBounce, 0.5, 0.765625},
        {tw::Ease::InOutBounce, 0.25, 0.1171875}, {tw::Ease::InOutBounce, 0.75, 0.8828125},
    };
    for (const Known& k : known) JAGE_CHECK(std::fabs(static_cast<double>(tw::evaluate(k.ease, k.t)) - k.value) < 1e-6);
}

// --- lanes ---------------------------------------------------------------------------------------------------------------

JAGE_TEST(lanes, a_move_lands_exactly_and_passes_through_the_eased_path) {
    Fixture fx;
    const e::Entity x = fx.make({1, 1, 1});
    const tw::Handle h = tw::move(fx.w, x, {3, 5, 7}, linear_ev(1));
    JAGE_CHECK(h.valid() && h.lane == tw::Lane::Position);
    fx.s.run(15);
    JAGE_CHECK(near3(fx.t(x).position, {2, 3, 4}, 1e-5f));
    fx.s.run(15);
    JAGE_CHECK(same(fx.t(x).position, {3, 5, 7}));
    const Seen ev = events_now(fx.w);
    JAGE_CHECK(ev.completed == 1 && ev.last_serial == h.serial);
}

// The shortest path at constant angular speed: 270 degrees about y is the 90 degrees the other way, in equal turns per step.
JAGE_TEST(lanes, a_rotation_takes_the_shortest_path_at_constant_speed) {
    Fixture fx;
    const e::Entity x = fx.make();
    const s::Quat to = tw::detail::euler_quat(0, 270, 0);
    (void)tw::rotate(fx.w, x, to, linear(1));
    s::Quat prev = fx.t(x).rotation;
    double first = -1;
    for (int k = 0; k < 30; ++k) {
        fx.s.run(1);
        const double a = quat_angle(prev, fx.t(x).rotation);
        if (first < 0) first = a;
        JAGE_CHECK(std::fabs(a - first) < 2e-5);
        prev = fx.t(x).rotation;
    }
    JAGE_CHECK(std::fabs(first * 30.0 - 3.14159265358979 / 2.0) < 1e-4);
    // the arrival is the quaternion the shorter arc ends on: -to, the same rotation
    const s::Quat end = fx.t(x).rotation;
    JAGE_CHECK(end.x == -to.x && end.y == -to.y && end.z == -to.z && end.w == -to.w);
}

// Euler degrees beyond 360: two whole turns about y pass through the identity halfway and a third of a turn at a sixth.
JAGE_TEST(lanes, euler_degrees_turn_beyond_three_hundred_sixty) {
    Fixture fx;
    const e::Entity x = fx.make();
    (void)tw::rotate_euler(fx.w, x, {0, 720, 0}, linear(1));
    fx.s.run(5);
    JAGE_CHECK(quat_angle(fx.t(x).rotation, tw::detail::euler_quat(0, 120, 0)) < 1e-5);
    fx.s.run(10);
    JAGE_CHECK(quat_angle(fx.t(x).rotation, s::Quat{0, 0, 0, 1}) < 1e-5);
    fx.s.run(15);
    const s::Quat q = tw::detail::euler_quat(0, 720, 0);
    JAGE_CHECK(fx.t(x).rotation.y == q.y && fx.t(x).rotation.w == q.w);
}

JAGE_TEST(lanes, relative_from_speed_snap_and_scale) {
    Fixture fx;
    const e::Entity a = fx.make({5, 0, 0});
    tw::Spec rel = linear(0.5);
    rel.relative = true;
    (void)tw::move(fx.w, a, {1, 0, 0}, rel);
    const e::Entity b = fx.make({0, 0, 0});
    tw::Spec from = linear(0.5);
    from.from = true;
    (void)tw::move(fx.w, b, {9, 9, 9}, from);
    JAGE_CHECK(same(fx.t(b).position, {9, 9, 9}));
    const e::Entity c = fx.make();
    tw::Spec speed = linear(5);
    speed.by_speed = true;
    const tw::Handle hc = tw::move(fx.w, c, {3, 4, 0}, speed);
    const e::Entity d = fx.make();
    tw::Spec snap = linear(1);
    snap.snap = true;
    (void)tw::move(fx.w, d, {10, 0, 0}, snap);
    (void)tw::scale(fx.w, d, {2, 4, 8}, linear(0.5));
    for (int k = 0; k < 15; ++k) {
        fx.s.run(1);
        JAGE_CHECK(fx.t(d).position.x == std::round(fx.t(d).position.x));
    }
    JAGE_CHECK(same(fx.t(a).position, {6, 0, 0}) && same(fx.t(b).position, {0, 0, 0}) && same(fx.t(d).scale, {2, 4, 8}));
    JAGE_CHECK(tw::alive(fx.w, hc));
    fx.s.run(15);
    JAGE_CHECK(!tw::alive(fx.w, hc) && same(fx.t(c).position, {3, 4, 0}));
}

JAGE_TEST(lanes, loops_restart_yoyo_incremental_and_endless) {
    Fixture fx;
    const e::Entity r = fx.make(), y = fx.make(), i = fx.make(), n = fx.make();
    tw::Spec sp = linear_ev(1.0 / 3.0);
    sp.loops = 2;
    sp.loop = tw::Loop::Restart;
    (void)tw::move(fx.w, r, {1, 0, 0}, sp);
    sp.loop = tw::Loop::Yoyo;
    (void)tw::move(fx.w, y, {1, 0, 0}, sp);
    sp.loop = tw::Loop::Incremental;
    sp.loops = 3;
    (void)tw::move(fx.w, i, {1, 0, 0}, sp);
    sp.loops = -1;
    sp.loop = tw::Loop::Yoyo;
    const tw::Handle hn = tw::move(fx.w, n, {1, 0, 0}, sp);
    int loops = 0;
    for (int k = 0; k < 30; ++k) { fx.s.run(1); loops += events_now(fx.w).loops; }
    JAGE_CHECK(same(fx.t(r).position, {1, 0, 0}) && same(fx.t(y).position, {0, 0, 0}) && same(fx.t(i).position, {3, 0, 0}));
    JAGE_CHECK(tw::alive(fx.w, hn));
    JAGE_CHECK(loops == 1 + 1 + 2 + 3);
    fx.s.run(300);
    JAGE_CHECK(tw::alive(fx.w, hn));
}

JAGE_TEST(lanes, a_delay_holds_the_value_and_starts_on_its_step) {
    Fixture fx;
    const e::Entity x = fx.make({2, 0, 0});
    tw::Spec sp = linear_ev(1);
    sp.delay = 0.5;
    (void)tw::move(fx.w, x, {5, 0, 0}, sp);
    for (int k = 0; k < 14; ++k) { fx.s.run(1); JAGE_CHECK(same(fx.t(x).position, {2, 0, 0}) && events_now(fx.w).started == 0); }
    fx.s.run(1);
    JAGE_CHECK(events_now(fx.w).started == 1);
    fx.s.run(30);
    JAGE_CHECK(same(fx.t(x).position, {5, 0, 0}) && events_now(fx.w).completed == 1);
}

JAGE_TEST(lanes, tween_and_group_time_scales) {
    Fixture fx;
    const e::Entity a = fx.make(), b = fx.make(), c = fx.make();
    tw::Spec fast = linear(1);
    fast.time_scale = 2;
    const tw::Handle ha = tw::move(fx.w, a, {1, 0, 0}, fast);
    tw::Spec slow = linear(1);
    slow.group = 7;
    JAGE_CHECK(tw::set_group_time_scale(fx.w, 7, 0.5));
    const tw::Handle hb = tw::move(fx.w, b, {1, 0, 0}, slow);
    tw::Spec frozen = linear(1);
    frozen.group = 9;
    const tw::Handle hc = tw::move(fx.w, c, {1, 0, 0}, frozen);
    JAGE_CHECK(tw::set_group_time_scale(fx.w, 9, 0));
    fx.s.run(15);
    JAGE_CHECK(!tw::alive(fx.w, ha) && same(fx.t(a).position, {1, 0, 0}));
    fx.s.run(44);
    JAGE_CHECK(tw::alive(fx.w, hb));
    fx.s.run(1);
    JAGE_CHECK(!tw::alive(fx.w, hb) && tw::alive(fx.w, hc) && same(fx.t(c).position, {0, 0, 0}));
    JAGE_CHECK(tw::group_time_scale(fx.w, 7) == 0.5 && tw::group_time_scale(fx.w, 3) == 1.0);
    JAGE_CHECK(tw::set_group_time_scale(fx.w, 9, 1));
    fx.s.run(30);
    JAGE_CHECK(!tw::alive(fx.w, hc));
}

// --- fields --------------------------------------------------------------------------------------------------------------

JAGE_TEST(fields, every_kind_the_property_curves_write) {
    Fixture fx;
    const e::Entity x = fx.make();
    TweenTestBody* body = fx.w.get<TweenTestBody>(x);
    body->spin = tw::detail::euler_quat(0, 10, 0);
    std::string error;
    tw::FieldBinding vy;
    JAGE_CHECK(tw::bind_field("TweenTestBody.velocity.y", vy, error));
    tw::FieldBinding green;
    JAGE_CHECK(tw::bind_field("TweenTestBody.tint.g", green, error));
    const s::Quat spin = tw::detail::euler_quat(0, 100, 0);
    const tw::Handle hs[] = {
        tw::field(fx.w, x, tw::bind(&TweenTestBody::speed), tw::value(2.5), linear(1)),
        tw::field(fx.w, x, tw::bind(&TweenTestBody::mass), tw::value(1e10), linear(1)),
        tw::field(fx.w, x, tw::bind(&TweenTestBody::count), tw::value(-7), linear(1)),
        tw::field(fx.w, x, tw::bind(&TweenTestBody::lit), tw::value(1), linear(1)),
        tw::field(fx.w, x, tw::bind(&TweenTestBody::level), tw::value(200), linear(1)),
        tw::field(fx.w, x, vy, tw::value(4), linear(1)),
        tw::field(fx.w, x, tw::bind(&TweenTestBody::spin), tw::value(static_cast<double>(spin.x), static_cast<double>(spin.y), static_cast<double>(spin.z), static_cast<double>(spin.w)), linear(1)),
        tw::field(fx.w, x, green, tw::value(0.25), linear(1)),
    };
    for (const tw::Handle& h : hs) JAGE_CHECK(h.valid() && h.lane == tw::Lane::Field);
    fx.s.run(15);
    body = fx.w.get<TweenTestBody>(x);
    JAGE_CHECK(std::fabs(body->speed - 1.25f) < 1e-6f && body->count == -4 && body->lit && body->level == 100 && std::fabs(body->velocity.y - 2.0f) < 1e-6f);
    const s::Quat mid = tw::detail::euler_quat(0, 55, 0);
    JAGE_CHECK(std::fabs(body->spin.y - mid.y) < 1e-6f && std::fabs(body->spin.w - mid.w) < 1e-6f && body->spin.x == 0.0f && body->spin.z == 0.0f);
    fx.s.run(15);
    body = fx.w.get<TweenTestBody>(x);
    JAGE_CHECK(body->speed == 2.5f && body->mass == 1e10 && body->count == -7 && body->lit && body->level == 200 && body->velocity.y == 4.0f && body->tint.g == 0.25f);
    JAGE_CHECK(body->spin.y == spin.y && body->spin.w == spin.w);
    for (const tw::Handle& h : hs) JAGE_CHECK(!tw::alive(fx.w, h));
}

JAGE_TEST(fields, bindings_and_kinds_are_refused_with_one_error) {
    Fixture fx;
    const e::Entity x = fx.make();
    tw::FieldBinding b;
    std::string error;
    JAGE_CHECK(!tw::bind_field("TweenTestBody.big", b, error) && error.find("i64") != std::string::npos);
    JAGE_CHECK(!tw::bind_field("TweenTestBody.nothing", b, error));
    JAGE_CHECK(!tw::bind_field("NoSuchComponent.x", b, error));
    JAGE_CHECK(!tw::bind_field("TweenTestBody.velocity.q", b, error));
    const std::uint64_t before = errors();
    const tw::Handle h = tw::field(fx.w, x, tw::bind(&TweenTestBody::big), tw::value(1), linear(1));
    JAGE_CHECK(!h.valid() && errors() == before + 1);
}

// A type registered after the systems attached is refused by name; a world without a Simulation takes it.
JAGE_TEST(fields, a_type_registered_after_the_attach_is_refused) {
    Fixture fx;
    s::register_declared<TweenLateBody>("TweenLateBody", 1, true, [](s::Builder<TweenLateBody>& b) { b.internal(); b.field("value", &TweenLateBody::value); });
    const e::TypeId types[] = {e::type_id<TweenLateBody>()};
    const e::Entity x = fx.w.create(types);
    const std::uint64_t before = errors();
    JAGE_CHECK(!tw::field(fx.w, x, tw::bind(&TweenLateBody::value), tw::value(1), linear(1)).valid());
    JAGE_CHECK(errors() == before + 1);
    e::World plain;
    const e::Entity y = plain.create(types);
    JAGE_CHECK(tw::field(plain, y, tw::bind(&TweenLateBody::value), tw::value(1), linear(1)).valid());
    Fixture later;
    const e::Entity z = later.w.create(types);
    JAGE_CHECK(tw::field(later.w, z, tw::bind(&TweenLateBody::value), tw::value(1), linear(1)).valid());
}

JAGE_TEST(fields, relative_quat_field_refuses_zero_and_normalises_end) {
    Fixture fx;
    const e::Entity x = fx.make();
    fx.w.get<TweenTestBody>(x)->spin = tw::detail::euler_quat(0, 10, 0);
    tw::Spec rel = linear(0.5);
    rel.relative = true;
    const std::uint64_t before = errors();
    JAGE_CHECK(!tw::field(fx.w, x, tw::bind(&TweenTestBody::spin), tw::value(0, 0, 0, 0), rel).valid());
    JAGE_CHECK(errors() == before + 1);
    const s::Quat q30 = tw::detail::euler_quat(0, 30, 0);
    const tw::Handle h = tw::field(fx.w, x, tw::bind(&TweenTestBody::spin),
                                   tw::value(2.0 * static_cast<double>(q30.x), 2.0 * static_cast<double>(q30.y),
                                             2.0 * static_cast<double>(q30.z), 2.0 * static_cast<double>(q30.w)),
                                   rel);
    JAGE_CHECK(h.valid());
    fx.s.run(15);
    JAGE_CHECK(!tw::alive(fx.w, h));
    const s::Quat got = fx.w.get_read<TweenTestBody>(x)->spin;
    const double norm = std::sqrt(static_cast<double>(got.x) * static_cast<double>(got.x) + static_cast<double>(got.y) * static_cast<double>(got.y) +
                                  static_cast<double>(got.z) * static_cast<double>(got.z) + static_cast<double>(got.w) * static_cast<double>(got.w));
    JAGE_CHECK(std::fabs(norm - 1.0) < 1e-6);
    const s::Quat want = tw::detail::euler_quat(0, 40, 0);
    JAGE_CHECK(std::fabs(got.x - want.x) < 1e-6f && std::fabs(got.y - want.y) < 1e-6f &&
               std::fabs(got.z - want.z) < 1e-6f && std::fabs(got.w - want.w) < 1e-6f);
}

// --- control -------------------------------------------------------------------------------------------------------------

JAGE_TEST(control, every_control_by_handle) {
    Fixture fx;
    const e::Entity x = fx.make();
    const tw::Handle h = tw::move(fx.w, x, {30, 0, 0}, linear_ev(1));
    fx.s.run(3);
    JAGE_CHECK(tw::control(fx.w, h, tw::Control::Pause));
    fx.s.run(10);
    JAGE_CHECK(same(fx.t(x).position, {3, 0, 0}) && tw::alive(fx.w, h));
    JAGE_CHECK(tw::control(fx.w, h, tw::Control::Resume));
    fx.s.run(2);
    JAGE_CHECK(same(fx.t(x).position, {5, 0, 0}));
    JAGE_CHECK(tw::control(fx.w, h, tw::Control::Seek, 0.5) && same(fx.t(x).position, {15, 0, 0}));
    JAGE_CHECK(tw::control(fx.w, h, tw::Control::TimeScale, 2));
    fx.s.run(1);
    JAGE_CHECK(same(fx.t(x).position, {17, 0, 0}));
    JAGE_CHECK(tw::control(fx.w, h, tw::Control::Rewind) && same(fx.t(x).position, {0, 0, 0}));
    fx.s.run(5);
    JAGE_CHECK(same(fx.t(x).position, {0, 0, 0}));
    JAGE_CHECK(tw::control(fx.w, h, tw::Control::Restart));
    fx.s.run(1);
    JAGE_CHECK(same(fx.t(x).position, {2, 0, 0}));
    JAGE_CHECK(tw::control(fx.w, h, tw::Control::Complete) && same(fx.t(x).position, {30, 0, 0}) && !tw::alive(fx.w, h));
    fx.s.run(1);
    JAGE_CHECK(events_now(fx.w).completed == 1);
    JAGE_CHECK(!tw::control(fx.w, h, tw::Control::Resume));
    const tw::Handle k = tw::move(fx.w, x, {0, 0, 0}, linear_ev(1));
    fx.s.run(3);
    const s::Vec3 at = fx.t(x).position;
    JAGE_CHECK(tw::control(fx.w, k, tw::Control::Kill));
    fx.s.run(1);
    JAGE_CHECK(same(fx.t(x).position, at) && events_now(fx.w).killed == 1 && !tw::alive(fx.w, k));
    tw::Spec back = linear_ev(1);
    const tw::Handle b = tw::move(fx.w, x, {at.x + 10, 0, 0}, back);
    fx.s.run(6);
    JAGE_CHECK(tw::control(fx.w, b, tw::Control::TimeScale, -1));
    fx.s.run(7);
    JAGE_CHECK(same(fx.t(x).position, at) && events_now(fx.w).rewound == 1 && tw::alive(fx.w, b));
}

JAGE_TEST(control, by_entity_tag_group_and_all) {
    Fixture fx;
    std::vector<e::Entity> xs;
    for (int i = 0; i < 6; ++i) {
        xs.push_back(fx.make());
        tw::Spec sp = linear(1);
        sp.tag = static_cast<std::uint32_t>(i % 2);
        sp.group = static_cast<std::uint16_t>(i % 3);
        (void)tw::move(fx.w, xs.back(), {1, 0, 0}, sp);
        (void)tw::scale(fx.w, xs.back(), {2, 2, 2}, sp);
    }
    tw::Filter f;
    f.by = tw::Filter::By::Entity;
    f.value = xs[0].id();
    JAGE_CHECK(tw::control_all(fx.w, f, tw::Control::Pause) == 2);
    f.by = tw::Filter::By::Tag;
    f.value = 1;
    JAGE_CHECK(tw::control_all(fx.w, f, tw::Control::Pause) == 6);
    f.by = tw::Filter::By::Group;
    f.value = 2;
    JAGE_CHECK(tw::control_all(fx.w, f, tw::Control::Kill) == 4);
    f.by = tw::Filter::By::All;
    JAGE_CHECK(tw::control_all(fx.w, f, tw::Control::Resume) == 8);
}

// With a delay: Rewind goes to the start of the delay, Seek counts the delay, Restart writes the start value at once.
JAGE_TEST(control, a_delay_counts_for_rewind_seek_and_restart) {
    Fixture fx;
    const e::Entity x = fx.make();
    tw::Spec sp = linear(1);
    sp.delay = 10.0 / 30.0;
    const tw::Handle h = tw::move(fx.w, x, {30, 0, 0}, sp);
    fx.s.run(15);
    JAGE_CHECK(near3(fx.t(x).position, {5, 0, 0}, 1e-4f));
    JAGE_CHECK(tw::control(fx.w, h, tw::Control::Rewind) && same(fx.t(x).position, {0, 0, 0}));
    jage::core::LoopTime ph;
    JAGE_CHECK(tw::phase(fx.w, h, ph) && ph.loops < 0);
    JAGE_CHECK(tw::control(fx.w, h, tw::Control::Seek, 0.5) && near3(fx.t(x).position, {5, 0, 0}, 1e-4f));
    fx.s.run(3);
    JAGE_CHECK(tw::control(fx.w, h, tw::Control::Restart) && same(fx.t(x).position, {0, 0, 0}));
    fx.s.run(10);
    JAGE_CHECK(same(fx.t(x).position, {0, 0, 0}));
    fx.s.run(1);
    JAGE_CHECK(same(fx.t(x).position, {1, 0, 0}));
}

// Complete lands where the loop mode ends; a Seek on a field handle writes the field.
JAGE_TEST(control, complete_ends_where_the_loop_mode_ends) {
    Fixture fx;
    const e::Entity y = fx.make(), i = fx.make(), f = fx.make();
    tw::Spec yoyo = linear(1);
    yoyo.loop = tw::Loop::Yoyo;
    yoyo.loops = 2;
    tw::Spec inc = linear(1);
    inc.loop = tw::Loop::Incremental;
    inc.loops = 3;
    const tw::Handle hy = tw::move(fx.w, y, {1, 0, 0}, yoyo), hi = tw::move(fx.w, i, {1, 0, 0}, inc);
    fx.s.run(4);
    JAGE_CHECK(tw::control(fx.w, hy, tw::Control::Complete) && same(fx.t(y).position, {0, 0, 0}));
    JAGE_CHECK(tw::control(fx.w, hi, tw::Control::Complete) && same(fx.t(i).position, {3, 0, 0}));
    const tw::Handle hf = tw::field(fx.w, f, tw::bind(&TweenTestBody::speed), tw::value(3), linear(1));
    JAGE_CHECK(tw::control(fx.w, hf, tw::Control::Seek, 0.5) && fx.w.get_read<TweenTestBody>(f)->speed == 1.5f);
}

// A negative time scale starts at the end and plays back to the start; a seek to the end holds there instead of completing.
JAGE_TEST(control, a_negative_time_scale_plays_from_the_end) {
    Fixture fx;
    const e::Entity x = fx.make();
    tw::Spec back = linear_ev(1);
    back.time_scale = -1;
    const tw::Handle h = tw::move(fx.w, x, {30, 0, 0}, back);
    fx.s.run(1);
    JAGE_CHECK(near3(fx.t(x).position, {29, 0, 0}, 1e-5f));
    JAGE_CHECK(tw::control(fx.w, h, tw::Control::Seek, 1.0) && same(fx.t(x).position, {30, 0, 0}) && tw::alive(fx.w, h));
    fx.s.run(30);
    JAGE_CHECK(same(fx.t(x).position, {0, 0, 0}) && events_now(fx.w).rewound == 1 && tw::alive(fx.w, h));
    const std::uint64_t n = errors();
    back.loops = -1;
    JAGE_CHECK(!tw::move(fx.w, x, {1, 0, 0}, back).valid() && errors() == n + 1);
    back.loops = 1;
    back.delay = 0.5;
    JAGE_CHECK(!tw::move(fx.w, x, {1, 0, 0}, back).valid() && errors() == n + 2);
}

// A step's records stay readable after a kill between steps, and a reader's callback may control and start tweens.
JAGE_TEST(control, records_survive_controls_between_steps_and_inside_the_reader) {
    Fixture fx;
    const e::Entity a = fx.make(), b = fx.make();
    (void)tw::move(fx.w, a, {1, 0, 0}, linear_ev(1.0 / 30.0));
    (void)tw::scale(fx.w, a, {2, 2, 2}, linear_ev(1.0 / 30.0));
    const tw::Handle running = tw::move(fx.w, b, {5, 0, 0}, linear_ev(1));
    fx.s.run(1);
    JAGE_CHECK(tw::control(fx.w, running, tw::Control::Kill));
    tw::EventReader reader(fx.w);
    int completed = 0, calls = 0;
    reader.each([&](const tw::Event& ev) {
        ++calls;
        if (ev.kind != tw::TweenEventKind::Completed) return;
        ++completed;
        (void)tw::rotate_euler(fx.w, ev.entity, {0, 90, 0}, linear_ev(1));
    });
    JAGE_CHECK(completed == 2 && calls == 2);
    fx.s.run(1);
    // b's kill, and the first of the reader's two rotations, replaced by the second
    JAGE_CHECK(events_now(fx.w).killed == 2);
}

// A second start on a lane takes its place: the first ends as Killed and its handle is dead.
JAGE_TEST(control, a_second_start_replaces_the_first) {
    Fixture fx;
    const e::Entity x = fx.make();
    const tw::Handle a = tw::move(fx.w, x, {1, 0, 0}, linear_ev(1));
    fx.s.run(2);
    const tw::Handle b = tw::move(fx.w, x, {0, 1, 0}, linear_ev(1));
    JAGE_CHECK(!tw::alive(fx.w, a) && tw::alive(fx.w, b) && a.serial != b.serial);
    fx.s.run(1);
    JAGE_CHECK(events_now(fx.w).killed == 1);
}

namespace {
// A chunk system of the Simulation group that records starts for every row on one step, as gameplay jobs do.
struct JobStarts {
    e::Query* query = nullptr;
    std::uint64_t step = 0;
    std::vector<tw::Handle> moves, fields;
    tw::Spec spec;
};
void job_starts(e::World& w, e::ChunkView& v, const sim::Tick& t, void* user) {
    auto& js = *static_cast<JobStarts*>(user);
    if (t.step != js.step) return;
    e::CommandBuffer& cmd = w.commands();
    const auto ents = v.entities();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        const std::uint32_t i = ents[r].index;
        js.moves[i] = tw::move(cmd, w, ents[r], {static_cast<float>(i), 2, 0}, js.spec);
        js.fields[i] = tw::field(cmd, w, ents[r], tw::bind(&TweenTestBody::speed), tw::value(4), js.spec);
    }
}
}  // namespace

// A start recorded from a chunk job lands as the same start made on the main thread after that step, bit for bit; its handles
// (a field handle by serial) control the track; a kill recorded from a job ends it; bad input is refused at the record or the apply.
JAGE_TEST(control, starts_and_kills_from_a_chunk_job) {
    constexpr int kRows = 50;
    Fixture job, main;
    e::QueryDesc d;
    d.all = {e::type_id<Transform>(), e::type_id<TweenTestBody>()};
    e::Query q(job.w, d);
    JobStarts js;
    js.query = &q;
    js.step = 3;
    js.spec = linear(0.5);
    js.spec.ease = tw::Ease::OutBack;
    sim::System sys;
    sys.name = "test.job_starts";
    sys.query = &q;
    sys.each = &job_starts;
    sys.user = &js;
    std::string error;
    JAGE_CHECK(job.s.add(std::move(sys), &error) != sim::kNoSystem);
    std::vector<e::Entity> a, b;
    for (int i = 0; i < kRows; ++i) { a.push_back(job.make()); b.push_back(main.make()); }
    std::uint32_t top = 0;
    for (const e::Entity x : a) top = x.index > top ? x.index : top;
    js.moves.resize(top + 1u);
    js.fields.resize(top + 1u);
    job.s.run(3);
    main.s.run(3);
    for (int i = 0; i < kRows; ++i) {
        const auto at = static_cast<float>(b[static_cast<std::size_t>(i)].index);
        (void)tw::move(main.w, b[static_cast<std::size_t>(i)], {at, 2, 0}, js.spec);
        (void)tw::field(main.w, b[static_cast<std::size_t>(i)], tw::bind(&TweenTestBody::speed), tw::value(4), js.spec);
    }
    const tw::Handle h = js.moves[a[0].index], f = js.fields[a[0].index];
    JAGE_CHECK(h.valid() && tw::alive(job.w, h) && f.lane == tw::Lane::Field && tw::alive(job.w, f));
    JAGE_CHECK(tw::control(job.w, f, tw::Control::Pause) && tw::control(job.w, f, tw::Control::Resume));
    std::size_t equal = 0;
    for (int k = 0; k < 20; ++k) {
        job.s.run(1);
        main.s.run(1);
        for (int i = 0; i < kRows; ++i) {
            const e::Entity x = a[static_cast<std::size_t>(i)], y = b[static_cast<std::size_t>(i)];
            equal += same(job.t(x).position, main.t(y).position) && job.w.get_read<TweenTestBody>(x)->speed == main.w.get_read<TweenTestBody>(y)->speed ? 1u : 0u;
        }
    }
    JAGE_CHECK(equal == 20u * kRows);
    JAGE_CHECK(same(job.t(a[1]).position, {static_cast<float>(a[1].index), 2, 0}));
    const tw::Handle again = tw::move(job.w.commands(), job.w, a[2], {9, 9, 9}, linear_ev(1));
    tw::control(job.w.commands(), again, tw::Control::Kill);
    job.s.run(1);
    JAGE_CHECK(!tw::alive(job.w, again));
    job.s.run(1);
    JAGE_CHECK(events_now(job.w).killed == 1);
    const std::uint64_t before = errors();
    tw::Spec bad = linear(1);
    bad.duration = std::nan("");
    JAGE_CHECK(!tw::move(job.w.commands(), job.w, a[3], {1, 1, 1}, bad).valid() && errors() == before + 1);
    job.w.destroy(a[4]);
    (void)tw::move(job.w.commands(), job.w, a[4], {1, 1, 1}, linear(1));
    job.s.run(1);
    JAGE_CHECK(errors() == before + 1);  // a target gone by the apply is dropped quietly
    // the same request twice in one scope is one start: no Killed for a track that keeps running
    const tw::Handle once = tw::move(job.w.commands(), job.w, a[5], {3, 3, 3}, linear_ev(1));
    const tw::Handle twice = tw::move(job.w.commands(), job.w, a[5], {3, 3, 3}, linear_ev(1));
    job.s.run(2);
    JAGE_CHECK(once == twice && tw::alive(job.w, once) && events_now(job.w).killed == 0);
    // an entity the same scope creates takes its tween at the playback
    const e::TypeId types[] = {e::type_id<Transform>()};
    const e::Entity spawned = job.w.commands().create(types);
    (void)tw::move(job.w.commands(), job.w, spawned, {0, 7, 0}, linear(0.1));
    job.s.run(5);
    e::QueryDesc only;
    only.all = {e::type_id<Transform>()};
    only.present = {e::type_id<tw::TweenPosition>()};
    only.absent = {e::type_id<TweenTestBody>()};
    e::Query fresh(job.w, only);
    std::size_t landed = 0;
    for (e::ChunkView& v : fresh.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) landed += same(v.get_read<Transform>()[r].position, {0, 7, 0}) ? 1u : 0u;
    JAGE_CHECK(landed == 1 && errors() == before + 1);
}

// A handle names its world: another world refuses it with one Error, in control, queries and through a command buffer.
JAGE_TEST(control, a_handle_used_on_a_second_world_is_refused) {
    Fixture a, b;
    const e::Entity x = a.make(), y = b.make();
    JAGE_CHECK(x.id() == y.id());
    const tw::Handle h = tw::move(a.w, x, {1, 0, 0}, linear(1));
    const tw::Handle g = tw::move(b.w, y, {1, 0, 0}, linear(1));
    JAGE_CHECK(h.serial == g.serial && h.owner == g.owner && !(h == g));
    const tw::WorldSlot sa = tw::world_slot_of(a.w);
    JAGE_CHECK(h.world_slot == sa.slot && h.world_epoch == sa.epoch && h.world_slot != 0);
    std::uint64_t n = errors();
    JAGE_CHECK(!tw::control(b.w, h, tw::Control::Pause) && errors() == n + 1);
    JAGE_CHECK(!tw::alive(b.w, h) && errors() == n + 2);
    jage::core::LoopTime ph;
    JAGE_CHECK(!tw::phase(b.w, h, ph) && errors() == n + 3);
    tw::control(b.w.commands(), h, tw::Control::Kill);
    b.s.run(1);
    a.s.run(1);
    JAGE_CHECK(errors() == n + 4 && tw::alive(b.w, g) && tw::alive(a.w, h));
    n = errors();
    JAGE_CHECK(!tw::control(a.w, tw::Handle{}, tw::Control::Pause) && errors() == n);
}

// A queued start's handle is valid at once: a pause before the drain holds the track at phase 0, as on a start applied first.
JAGE_TEST(control, a_start_queued_and_controlled_before_its_apply_behaves_as_one_applied_first) {
    Fixture q, d;
    const e::Entity x = q.make({1, 0, 0}), y = d.make({1, 0, 0});
    tw::StartRecord rec;
    rec.entity = x;
    rec.op = tw::StartOp::Move;
    rec.to = tw::value(31, 0, 0);
    rec.spec = linear(1);
    const tw::Handle h = tw::enqueue(q.w, rec);
    JAGE_CHECK(h.valid() && h.lane == tw::Lane::Position && same(q.t(x).position, {1, 0, 0}));
    const tw::Handle k = tw::move(d.w, y, {31, 0, 0}, linear(1));
    JAGE_CHECK(tw::control(q.w, h, tw::Control::Pause) && tw::control(d.w, k, tw::Control::Pause));
    q.s.run(10);
    d.s.run(10);
    jage::core::LoopTime ph{7, 7};
    JAGE_CHECK(tw::phase(q.w, h, ph) && ph == (jage::core::LoopTime{}) && same(q.t(x).position, {1, 0, 0}));
    JAGE_CHECK(tw::control(q.w, h, tw::Control::Resume) && tw::control(d.w, k, tw::Control::Resume));
    std::size_t equal = 0;
    for (int i = 0; i < 40; ++i) {
        q.s.run(1);
        d.s.run(1);
        equal += same(q.t(x).position, d.t(y).position) ? 1u : 0u;
    }
    JAGE_CHECK(equal == 40 && same(q.t(x).position, {31, 0, 0}) && !tw::alive(q.w, h));
    // without a call between, the step's playback drains the queue before the kernels: a field start by serial
    rec.op = tw::StartOp::Field;
    rec.binding = tw::bind(&TweenTestBody::speed);
    rec.to = tw::value(3);
    const tw::Handle f = tw::enqueue(q.w, rec);
    const tw::Handle m = tw::field(d.w, y, tw::bind(&TweenTestBody::speed), tw::value(3), linear(1));
    q.s.run(15);
    d.s.run(15);
    JAGE_CHECK(f.lane == tw::Lane::Field && q.w.get_read<TweenTestBody>(x)->speed == 1.5f && d.w.get_read<TweenTestBody>(y)->speed == 1.5f);
    JAGE_CHECK(tw::alive(q.w, f) && tw::alive(d.w, m) && tw::control(q.w, f, tw::Control::Kill) && !tw::alive(q.w, f));
    const std::uint64_t n = errors();
    rec.spec.duration = -1;
    JAGE_CHECK(!tw::enqueue(q.w, rec).valid() && errors() == n + 1);
    q.w.destroy(x);
    rec.spec = linear(1);
    JAGE_CHECK(!tw::enqueue(q.w, rec).valid() && errors() == n + 2);
}

// A start queued before a Simulation attaches applies at its first step; a start queued before a Simulation leaves survives until drained or a new Simulation attaches.
JAGE_TEST(control, a_start_queued_before_the_simulation_attaches_applies_at_its_first_step) {
    e::World w;
    const e::TypeId types[] = {e::type_id<Transform>()};
    const e::Entity x = w.create(types);
    tw::StartRecord rec;
    rec.entity = x;
    rec.op = tw::StartOp::Move;
    rec.to = tw::value(30, 0, 0);
    rec.spec = linear(1);
    const tw::Handle h = tw::enqueue(w, rec);
    JAGE_CHECK(h.valid());
    sim::Simulation s{w, 30};
    s.run(1);
    JAGE_CHECK(tw::alive(w, h) && near3(w.get_read<Transform>(x)->position, {1, 0, 0}, 1e-5f));
    // a start queued before a Simulation is destroyed while the world stays alive survives for a later drain and for a new Simulation
    e::World w2;
    const e::Entity y = w2.create(types);
    tw::Handle h2;
    {
        sim::Simulation temp{w2, 30};
        rec.entity = y;
        h2 = tw::enqueue(w2, rec);
        JAGE_CHECK(h2.valid());
    }
    tw::drain(w2);
    JAGE_CHECK(tw::alive(w2, h2));
    // also when a new Simulation attaches without an explicit drain between
    e::World w3;
    const e::Entity z = w3.create(types);
    tw::Handle h3;
    {
        sim::Simulation temp{w3, 30};
        rec.entity = z;
        h3 = tw::enqueue(w3, rec);
        JAGE_CHECK(h3.valid());
    }
    sim::Simulation next{w3, 30};
    next.run(1);
    JAGE_CHECK(tw::alive(w3, h3) && near3(w3.get_read<Transform>(z)->position, {1, 0, 0}, 1e-5f));
}

// --- errors --------------------------------------------------------------------------------------------------------------

JAGE_TEST(errors, bad_input_gives_an_invalid_handle_and_one_error) {
    Fixture fx;
    const e::Entity x = fx.make();
    auto refused = [&](tw::Handle h, std::uint64_t before) { return !h.valid() && errors() == before + 1; };
    tw::Spec sp = linear(std::nan(""));
    std::uint64_t n = errors();
    JAGE_CHECK(refused(tw::move(fx.w, x, {1, 0, 0}, sp), n));
    sp = linear(-1);
    n = errors();
    JAGE_CHECK(refused(tw::move(fx.w, x, {1, 0, 0}, sp), n));
    sp = linear(1);
    sp.delay = -0.5;
    n = errors();
    JAGE_CHECK(refused(tw::move(fx.w, x, {1, 0, 0}, sp), n));
    sp = linear(1);
    sp.loops = 0;
    n = errors();
    JAGE_CHECK(refused(tw::move(fx.w, x, {1, 0, 0}, sp), n));
    sp = linear(0);
    sp.loops = -1;
    n = errors();
    JAGE_CHECK(refused(tw::move(fx.w, x, {1, 0, 0}, sp), n));
    n = errors();
    JAGE_CHECK(refused(tw::move(fx.w, x, {std::numeric_limits<float>::infinity(), 0, 0}, linear(1)), n));
    sp = linear(1);
    sp.time_scale = std::nan("");
    n = errors();
    JAGE_CHECK(refused(tw::scale(fx.w, x, {1, 1, 1}, sp), n));
    n = errors();
    JAGE_CHECK(refused(tw::rotate(fx.w, x, s::Quat{0, 0, 0, 0}, linear(1)), n));
    const e::Entity bare = fx.w.create<TweenTestBody>();
    n = errors();
    JAGE_CHECK(refused(tw::move(fx.w, bare, {1, 0, 0}, linear(1)), n));
    fx.w.destroy(bare);
    n = errors();
    JAGE_CHECK(refused(tw::field(fx.w, bare, tw::bind(&TweenTestBody::speed), tw::value(1), linear(1)), n));
    const tw::Handle live = tw::move(fx.w, x, {10, 0, 0}, linear(1));
    n = errors();
    JAGE_CHECK(!tw::control(fx.w, live, tw::Control::Seek, -0.1) && errors() == n + 1);
    tw::Spec endless = linear(1);
    endless.loops = -1;
    endless.group = 4;
    const tw::Handle he = tw::scale(fx.w, x, {2, 2, 2}, endless);
    n = errors();
    JAGE_CHECK(!tw::control(fx.w, he, tw::Control::TimeScale, -1) && errors() == n + 1);
    n = errors();
    JAGE_CHECK(!tw::set_group_time_scale(fx.w, 4, -1) && errors() == n + 1 && tw::group_time_scale(fx.w, 4) == 1.0);
    tw::Spec delayed = linear(1);
    delayed.delay = 0.2;
    const tw::Handle hd = tw::rotate_euler(fx.w, x, {0, 90, 0}, delayed);
    n = errors();
    JAGE_CHECK(!tw::control(fx.w, hd, tw::Control::TimeScale, -1) && errors() == n + 1);
}

// Zero duration writes the end value at the start call and fires Completed in the next step.
JAGE_TEST(errors, zero_duration_writes_the_end_at_once) {
    Fixture fx;
    const e::Entity x = fx.make();
    const std::uint64_t n = errors();
    const tw::Handle h = tw::move(fx.w, x, {7, 8, 9}, linear_ev(0));
    JAGE_CHECK(h.valid() && errors() == n && same(fx.t(x).position, {7, 8, 9}) && !tw::alive(fx.w, h));
    fx.s.run(1);
    const Seen ev = events_now(fx.w);
    JAGE_CHECK(ev.completed == 1 && ev.last_serial == h.serial);
    tw::Spec delayed = linear(0);
    delayed.delay = 0.2;
    const tw::Handle d = tw::move(fx.w, x, {1, 1, 1}, delayed);
    fx.s.run(5);
    JAGE_CHECK(same(fx.t(x).position, {7, 8, 9}) && tw::alive(fx.w, d));
    fx.s.run(1);
    JAGE_CHECK(same(fx.t(x).position, {1, 1, 1}) && !tw::alive(fx.w, d));
}

// --- lifetime ------------------------------------------------------------------------------------------------------------

JAGE_TEST(lifetime, a_destroyed_entity_takes_its_tracks_along) {
    Fixture fx;
    const e::Entity x = fx.make();
    const tw::Handle h = tw::move(fx.w, x, {1, 0, 0}, linear(1));
    (void)tw::field(fx.w, x, tw::bind(&TweenTestBody::speed), tw::value(3), linear(1));
    fx.s.run(3);
    const std::uint64_t n = errors();
    fx.w.destroy(x);
    fx.s.run(40);
    JAGE_CHECK(!tw::alive(fx.w, h) && errors() == n);
    e::QueryDesc d;
    d.any = {e::type_id<tw::TweenPosition>(), e::type_id<tw::TweenFields>(), e::type_id<tw::TweenEvents>()};
    d.include_disabled = true;
    e::Query q(fx.w, d);
    JAGE_CHECK(q.entity_count() == 0);
}

// A disabled entity's running track is not stepped; its ended track still goes after the window.
JAGE_TEST(lifetime, a_disabled_entity_is_not_stepped_and_its_ended_track_goes) {
    Fixture fx;
    const e::Entity x = fx.make(), y = fx.make();
    (void)tw::move(fx.w, x, {1, 0, 0}, linear(1));
    (void)tw::move(fx.w, y, {1, 0, 0}, linear(0.1));
    fx.s.run(5);
    fx.w.set_enabled(x, false);
    fx.w.set_enabled(y, false);
    const s::Vec3 held = fx.t(x).position;
    fx.s.run(80);
    JAGE_CHECK(same(fx.t(x).position, held) && fx.w.has<tw::TweenPosition>(x) && !fx.w.has<tw::TweenPosition>(y));
}

// An ended track stays for the keep window (a restart inside it moves nothing), then goes; a paused one stays.
JAGE_TEST(lifetime, an_ended_track_stays_for_its_window_then_goes) {
    Fixture fx;
    const e::Entity x = fx.make(), p = fx.make();
    const tw::Handle hp = tw::move(fx.w, p, {1, 0, 0}, linear(1));
    JAGE_CHECK(tw::control(fx.w, hp, tw::Control::Pause));
    // the first sweep step at or after the end of the window
    auto removal = [](std::uint32_t off, std::uint32_t keep) {
        std::uint32_t t = off + keep;
        while (t % tw::kSweepEvery != 0) ++t;
        return t;
    };
    auto check_window = [&](std::uint32_t keep, float to) {
        (void)tw::move(fx.w, x, {to, 0, 0}, linear_ev(0.1));
        fx.s.run(3);
        JAGE_CHECK(fx.w.has<tw::TweenPosition>(x) && !fx.w.component_enabled(x, e::type_id<tw::TweenPosition>()));
        const std::uint32_t off = fx.w.get_read<tw::TweenPositionSpec>(x)->spec.off_since;
        const std::uint32_t gone = removal(off, keep);
        while (fx.w.tick() + 1 < gone) {
            fx.s.run(1);
            JAGE_CHECK(fx.w.has<tw::TweenPosition>(x) && fx.w.has<tw::TweenPositionSpec>(x));
        }
        fx.s.run(1);
        JAGE_CHECK(fx.w.tick() == gone && !fx.w.has<tw::TweenPosition>(x) && !fx.w.has<tw::TweenPositionSpec>(x) && fx.w.has<tw::TweenEvents>(x));
        fx.s.run(tw::kSweepEvery);
        JAGE_CHECK(!fx.w.has<tw::TweenEvents>(x));
    };
    check_window(tw::kDefaultKeepSteps, 1);
    JAGE_CHECK(fx.w.has<tw::TweenPosition>(p) && tw::alive(fx.w, hp));
    JAGE_CHECK(tw::set_keep_steps(fx.w, 4) && tw::keep_steps(fx.w) == 4);
    check_window(4, 2);
    JAGE_CHECK(fx.w.has<tw::TweenPosition>(p) && tw::alive(fx.w, hp));
}

// 1 000 entities, each tweened again every 10 steps over 1 000 steps: no structural move after the first start.
JAGE_TEST(lifetime, a_tween_started_again_and_again_moves_no_row) {
    Fixture fx;
    std::vector<e::Entity> xs;
    for (int i = 0; i < 1000; ++i) xs.push_back(fx.make());
    for (const e::Entity x : xs) (void)tw::move(fx.w, x, {1, 0, 0}, linear(0.2));
    std::vector<const e::Archetype*> where;
    for (const e::Entity x : xs) where.push_back(fx.w.archetype_of(x));
    std::size_t moved = 0;
    for (int k = 1; k <= 1000; ++k) {
        fx.s.run(1);
        if (k % 10 == 0)
            for (std::size_t i = 0; i < xs.size(); ++i) (void)tw::move(fx.w, xs[i], {static_cast<float>(k % 7), 0, 0}, linear(0.2));
        for (std::size_t i = 0; i < xs.size(); ++i) moved += fx.w.archetype_of(xs[i]) != where[i] ? 1u : 0u;
    }
    JAGE_CHECK(moved == 0);
}

// While tracks run the systems show their zones and counters; once every window has passed: no chunk, no zone, no counter.
JAGE_TEST(lifetime, nothing_tweening_costs_no_chunk_no_zone_no_counter) {
    Fixture fx;
    for (int i = 0; i < 100; ++i) (void)tw::move(fx.w, fx.make(), {1, 0, 0}, linear(0.1));
    auto tween_seen = [](const jage::core::Capture& cap, bool& zone, bool& counter) {
        zone = counter = false;
        for (const jage::core::Zone& z : cap.zones) zone = zone || z.name.substr(0, 6) == "tween.";
        for (const jage::core::CounterSample& c : cap.counters) counter = counter || c.subsystem == "tween";
    };
    jage::core::reset();
    fx.s.run(2);
    bool zone = false, counter = false;
    tween_seen(jage::core::capture(), zone, counter);
    JAGE_CHECK(zone && counter);
    fx.s.run(1 + tw::kDefaultKeepSteps + 2 * tw::kSweepEvery);
    e::QueryDesc d;
    d.any = {e::type_id<tw::TweenPosition>(), e::type_id<tw::TweenRotation>(), e::type_id<tw::TweenScale>(), e::type_id<tw::TweenFields>(),
             e::type_id<tw::TweenPositionSpec>(), e::type_id<tw::TweenRotationSpec>(), e::type_id<tw::TweenScaleSpec>(), e::type_id<tw::TweenFieldSpecs>(),
             e::type_id<tw::TweenEvents>()};
    d.include_disabled = true;
    e::Query q(fx.w, d);
    JAGE_CHECK(q.chunks().empty());
    jage::core::reset();
    fx.s.run(20);
    tween_seen(jage::core::capture(), zone, counter);
    JAGE_CHECK(!zone && !counter);
}

JAGE_TEST(lifetime, a_removed_transform_ends_its_tracks_as_killed) {
    Fixture fx;
    const e::Entity x = fx.make();
    const tw::Handle hm = tw::move(fx.w, x, {10, 0, 0}, linear_ev(1));
    const tw::Handle hr = tw::rotate_euler(fx.w, x, {0, 90, 0}, linear_ev(1));
    const tw::Handle hs = tw::scale(fx.w, x, {2, 2, 2}, linear_ev(1));
    JAGE_CHECK(hm.valid() && hr.valid() && hs.valid());
    fx.s.run(3);
    fx.w.remove(x, e::type_id<Transform>());
    fx.s.run(1);
    JAGE_CHECK(!tw::alive(fx.w, hm) && !tw::alive(fx.w, hr) && !tw::alive(fx.w, hs));
    JAGE_CHECK(events_now(fx.w).killed == 3);
    fx.s.run(tw::kDefaultKeepSteps + 2 * tw::kSweepEvery);
    e::QueryDesc d;
    d.any = {e::type_id<tw::TweenPosition>(), e::type_id<tw::TweenRotation>(), e::type_id<tw::TweenScale>(),
             e::type_id<tw::TweenPositionSpec>(), e::type_id<tw::TweenRotationSpec>(), e::type_id<tw::TweenScaleSpec>(),
             e::type_id<tw::TweenEvents>()};
    d.include_disabled = true;
    e::Query q(fx.w, d);
    JAGE_CHECK(q.chunks().empty());
}

// Removing a track outside the sweep (editor or user w.remove) removes its cold spec companion on the next step.
JAGE_TEST(lifetime, removing_a_track_outside_the_sweep_removes_its_cold_companion) {
    Fixture fx;
    const e::Entity x = fx.make();
    (void)tw::move(fx.w, x, {10, 0, 0}, linear(1));
    (void)tw::rotate_euler(fx.w, x, {0, 90, 0}, linear(1));
    (void)tw::scale(fx.w, x, {2, 2, 2}, linear(1));
    (void)tw::field(fx.w, x, tw::bind(&TweenTestBody::speed), tw::value(5), linear(1));
    JAGE_CHECK(fx.w.has<tw::TweenPositionSpec>(x) && fx.w.has<tw::TweenRotationSpec>(x) &&
               fx.w.has<tw::TweenScaleSpec>(x) && fx.w.has<tw::TweenFieldSpecs>(x));
    fx.w.remove(x, e::type_id<tw::TweenPosition>());
    fx.w.remove(x, e::type_id<tw::TweenRotation>());
    fx.w.remove(x, e::type_id<tw::TweenScale>());
    fx.w.remove(x, e::type_id<tw::TweenFields>());
    fx.s.run(1);
    JAGE_CHECK(!fx.w.has<tw::TweenPositionSpec>(x) && !fx.w.has<tw::TweenRotationSpec>(x) &&
               !fx.w.has<tw::TweenScaleSpec>(x) && !fx.w.has<tw::TweenFieldSpecs>(x));
}

// --- determinism ---------------------------------------------------------------------------------------------------------

// tween-mix: identical hashes with 1, 2, 4, 8 and all workers on the pool and inline; the final hash pinned.
JAGE_TEST(determinism, equal_hashes_on_every_worker_count_and_inline) {
    const e::Scenario* sc = e::find_scenario("tween-mix");
    JAGE_CHECK(sc != nullptr);
    if (sc == nullptr) return;
    e::DeterminismOptions o;
    o.scenario.entities = 500;
    o.scenario.steps = 400;
    const e::DeterminismReport r = e::check_determinism(*sc, o);
    std::printf("tween-mix: %s, final %s, runs %zu %s\n", r.identical ? "identical" : "DIFFERENT", e::hash_text(r.final_hash).c_str(), r.runs.size(), r.error.c_str());
    if (!r.identical) std::printf("first difference: step %llu, %s, %s\n", static_cast<unsigned long long>(r.step), r.system.c_str(), r.component.c_str());
    JAGE_CHECK(r.identical && r.error.empty());
    JAGE_CHECK(r.final_hash == 0xc910829d29b418a7ull);
}

// tween-jobs: starts and controls recorded by chunk jobs, applied in key order: one hash on every worker count and inline.
JAGE_TEST(determinism, chunk_job_starts_give_one_hash_on_every_worker_count) {
    const e::Scenario* sc = e::find_scenario("tween-jobs");
    JAGE_CHECK(sc != nullptr);
    if (sc == nullptr) return;
    e::DeterminismOptions o;
    o.scenario.entities = 400;
    o.scenario.steps = 300;
    const e::DeterminismReport r = e::check_determinism(*sc, o);
    std::printf("tween-jobs: %s, final %s, runs %zu %s\n", r.identical ? "identical" : "DIFFERENT", e::hash_text(r.final_hash).c_str(), r.runs.size(), r.error.c_str());
    if (!r.identical) std::printf("first difference: step %llu, %s, %s\n", static_cast<unsigned long long>(r.step), r.system.c_str(), r.component.c_str());
    JAGE_CHECK(r.identical && r.error.empty());
    JAGE_CHECK(r.final_hash == 0x9a29cf355c68b6c2ull);
}

// tween-queue: queued starts across all five StartOps, pre-drain controls and playback-drained starts: equal on every worker count.
JAGE_TEST(determinism, queued_starts_give_one_hash_on_every_worker_count) {
    const e::Scenario* sc = e::find_scenario("tween-queue");
    JAGE_CHECK(sc != nullptr);
    if (sc == nullptr) return;
    e::DeterminismOptions o;
    o.scenario.entities = 400;
    o.scenario.steps = 300;
    const e::DeterminismReport r = e::check_determinism(*sc, o);
    std::printf("tween-queue: %s, final %s, runs %zu %s\n", r.identical ? "identical" : "DIFFERENT", e::hash_text(r.final_hash).c_str(), r.runs.size(), r.error.c_str());
    if (!r.identical) std::printf("first difference: step %llu, %s, %s\n", static_cast<unsigned long long>(r.step), r.system.c_str(), r.component.c_str());
    JAGE_CHECK(r.identical && r.error.empty());
    JAGE_CHECK(r.final_hash == 0x93cfa0d045aaeb0full);
}

// tween-channels: axis masks, world space under moving parents, FromTo, retarget, loop delay and end delay across all worker counts.
JAGE_TEST(determinism, channels_scenario_gives_one_hash_on_every_worker_count) {
    const e::Scenario* sc = e::find_scenario("tween-channels");
    JAGE_CHECK(sc != nullptr);
    if (sc == nullptr) return;
    e::DeterminismOptions o;
    o.scenario.entities = 300;
    o.scenario.steps = 250;
    const e::DeterminismReport r = e::check_determinism(*sc, o);
    std::printf("tween-channels: %s, final %s, runs %zu %s\n", r.identical ? "identical" : "DIFFERENT", e::hash_text(r.final_hash).c_str(), r.runs.size(), r.error.c_str());
    if (!r.identical) std::printf("first difference: step %llu, %s, %s\n", static_cast<unsigned long long>(r.step), r.system.c_str(), r.component.c_str());
    JAGE_CHECK(r.identical && r.error.empty());
    JAGE_CHECK(r.final_hash == 0xdf970941e9d7d09cull);
}

namespace {
// One step of the script for two live worlds: direct, queued and command-buffer starts, controls by handle and filter.
void scripted_step(Fixture& fx, const std::vector<e::Entity>& xs, std::vector<tw::Handle>& hs, int k) {
    const e::Entity x = xs[static_cast<std::size_t>(k * 5 % 64)];
    tw::Spec sp = linear(0.2 + 0.01 * k);
    sp.loops = 1 + k % 3;
    sp.loop = static_cast<tw::Loop>(k % 3);
    if (k % 3 == 0) hs.push_back(tw::move(fx.w, x, {1, static_cast<float>(k), 0}, sp));
    if (k % 3 == 1) {
        tw::StartRecord rec;
        rec.entity = x;
        rec.op = k % 2 == 0 ? tw::StartOp::RotateEuler : tw::StartOp::Field;
        rec.to = tw::value(static_cast<double>(k) * 7.0, 0.5, 0);
        rec.binding = tw::bind(&TweenTestBody::speed);
        rec.spec = sp;
        hs.push_back(tw::enqueue(fx.w, rec));
    }
    if (k % 3 == 2) hs.push_back(tw::scale(fx.w.commands(), fx.w, x, {2, 1, 2}, sp));
    if (k % 7 == 0 && !hs.empty()) (void)tw::control(fx.w, hs[static_cast<std::size_t>(k) % hs.size()], tw::Control::Pause);
    if (k % 11 == 0) { tw::Filter f; (void)tw::control_all(fx.w, f, tw::Control::Resume); }
    fx.s.run(1);
}
}  // namespace

// The world slot lives in handles only: two live worlds of one process stepped interleaved end with the same hash.
JAGE_TEST(determinism, two_worlds_in_one_process_run_one_script_to_equal_hashes) {
    Fixture a;
    e::World spacer;
    (void)spacer;
    Fixture b;
    std::vector<e::Entity> xa, xb;
    for (int i = 0; i < 64; ++i) {
        xa.push_back(a.make({static_cast<float>(i), 0, 0}));
        xb.push_back(b.make({static_cast<float>(i), 0, 0}));
    }
    std::vector<tw::Handle> ha, hb;
    for (int k = 0; k < 120; ++k) {
        scripted_step(a, xa, ha, k);
        scripted_step(b, xb, hb, k);
    }
    const std::uint64_t first = e::world_hash(a.w);
    const std::uint64_t second = e::world_hash(b.w);
    std::printf("two worlds: %s and %s\n", e::hash_text(first).c_str(), e::hash_text(second).c_str());
    JAGE_CHECK(first == second && first != 0);
}

namespace {
// The schedule of the snapshot test: starts and controls as a pure function of the step.
void drive(e::World& w, std::uint64_t step) {
    e::QueryDesc d;
    d.all = {e::type_id<TweenTestBody>()};
    e::Query q(w, d);
    std::size_t i = 0;
    for (e::ChunkView& v : q.chunks()) {
        const auto ents = v.entities();
        for (std::uint32_t r = 0; r < v.count; ++r, ++i) {
            if ((i + step) % 17 != 0) continue;
            auto rng = jage::core::Rng::stream(5, "tween-snap", i, step);
            tw::Spec sp;
            sp.duration = 0.1 + rng.uniform();
            sp.ease = static_cast<tw::Ease>(rng.below(tw::kEaseCount));
            sp.loops = rng.chance(0.3) ? -1 : 2;
            sp.loop = static_cast<tw::Loop>(rng.below(3));
            sp.delay = rng.chance(0.3) ? 0.2 : 0.0;
            sp.group = static_cast<std::uint16_t>(i % 3);
            sp.tag = static_cast<std::uint32_t>(i % 2);
            if (i % 5 == 0 && sp.loops > 0 && sp.delay == 0.0) sp.time_scale = -0.75;
            sp.watched = rng.chance(0.25);
            sp.record_events = rng.chance(0.25);
            switch (rng.below(4)) {
                case 0: (void)tw::move(w, ents[r], {static_cast<float>(rng.uniform(-5, 5)), 1, 0}, sp); break;
                case 1: (void)tw::rotate_euler(w, ents[r], {0, static_cast<float>(rng.uniform(-400, 400)), 0}, sp); break;
                case 2: (void)tw::scale(w, ents[r], {2, 1, 2}, sp); break;
                default: (void)tw::field(w, ents[r], tw::bind(&TweenTestBody::tint), tw::value(rng.uniform(), 0.5, 0.5, 1), sp); break;
            }
        }
    }
    if (step % 50 == 25) { tw::Filter f; (void)tw::control_all(w, f, tw::Control::Pause); }
    if (step % 50 == 30) { tw::Filter f; (void)tw::control_all(w, f, tw::Control::Resume); }
    tw::Filter tagged;
    tagged.by = tw::Filter::By::Tag;
    tagged.value = 1;
    if (step == 395) (void)tw::control_all(w, tagged, tw::Control::Pause);
    if (step == 410) (void)tw::control_all(w, tagged, tw::Control::Resume);
    if (step == 390) (void)tw::set_group_time_scale(w, 1, 0.5);
    if (step == 450) (void)tw::set_group_time_scale(w, 2, 1.5);
    if (step == 380) (void)tw::set_keep_steps(w, 24);
}
}  // namespace

// A snapshot at step 400 continues identically: every hash from 401 to 600 equals the uninterrupted run's.
JAGE_TEST(determinism, a_snapshot_at_step_four_hundred_continues_identically) {
    std::vector<std::uint64_t> straight;
    std::vector<std::uint8_t> bytes;
    {
        Fixture fx;
        for (int i = 0; i < 300; ++i) (void)fx.make({static_cast<float>(i % 17), 0, 0});
        for (std::uint64_t k = 1; k <= 600; ++k) {
            drive(fx.w, k);
            fx.s.run(1);
            if (k == 400) {
                std::string error;
                JAGE_CHECK(sim::capture(fx.s, nullptr, bytes, error));
            }
            if (k > 400) straight.push_back(e::world_hash(fx.w));
        }
    }
    std::string error;
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (snap == nullptr) return;
    e::World w;
    sim::Simulation s(w, 30);
    JAGE_CHECK(sim::restore(snap, s, nullptr, error));
    std::size_t equal = 0;
    for (std::uint64_t k = 401; k <= 600; ++k) {
        drive(w, k);
        s.run(1);
        equal += e::world_hash(w) == straight[static_cast<std::size_t>(k - 401)] ? 1u : 0u;
    }
    JAGE_CHECK(equal == 200);
}

// --- allocations ---------------------------------------------------------------------------------------------------------

// After warm-up the tween code allocates nothing: kernels on every chunk, starts, restarts, pauses, kills and event reads.
JAGE_TEST(allocations, none_after_warm_up) {
    if (!jage::test_alloc::counts()) return;
    auto alloc_now = [] { return jage::test_alloc::count.load(std::memory_order_relaxed); };
    e::World w;
    tw::detail::State st(w, 30);
    std::vector<e::Entity> xs;
    for (int i = 0; i < 2000; ++i) {
        const e::TypeId types[] = {e::type_id<Transform>(), e::type_id<TweenTestBody>()};
        xs.push_back(w.create(types));
    }
    std::vector<tw::Handle> hs(xs.size());
    tw::EventReader reader(w);
    std::vector<tw::EventEntry> list_events;
    std::uint64_t seen = 0, list_seen = 0;
    std::uint64_t engine = 0, added = 0;
    auto step = [&] {
        w.advance_tick();
        for (e::ChunkView& v : st.transform_query.chunks()) tw::detail::transform_kernel(w, v, &st);
        for (e::ChunkView& v : st.fields_query.chunks()) tw::detail::fields_kernel(w, v, &st);
        for (e::ChunkView& v : st.world_driver_query.chunks()) tw::detail::world_kernel(w, v, &st);
        for (e::ChunkView& v : st.events_query.chunks()) tw::detail::events_kernel(w, v, &st);
        const std::uint64_t before = alloc_now();
        w.playback();
        engine += alloc_now() - before;
    };
    auto cycle = [&](int k) {
        for (std::size_t i = 0; i < xs.size(); ++i) {
            if ((i + static_cast<std::size_t>(k)) % 10 != 0) continue;
            // every hundred steps these rest long enough for the sweeper to remove their tracks, then start again
            if (i % 10 == 7 && (k / 100) % 2 == 1) continue;
            tw::Spec sp = linear(0.2);
            sp.ease = static_cast<tw::Ease>(i % tw::kEaseCount);
            sp.watched = i % 3 == 0;
            sp.record_events = i % 2 == 0 || i % 10 == 8;
            // a start that adds the track moves the row: ecs::World::add allocates, counted apart
            const bool has_track = w.has<tw::TweenPosition>(xs[i]) || w.has<tw::TweenRotation>(xs[i]) || w.has<tw::TweenScale>(xs[i]) ||
                                   w.has<tw::TweenChannels>(xs[i]) || w.has<tw::TweenFields>(xs[i]);
            const bool moves = !has_track || (sp.record_events && !w.has<tw::TweenEvents>(xs[i])) ||
                               (i % 5 == 0 && (!w.has<tw::TweenPosition>(xs[i]) || !w.has<tw::TweenChannels>(xs[i])));
            const std::uint64_t before = alloc_now();
            if (i % 5 == 0) {
                (void)tw::move_x(w, xs[i], static_cast<float>(k % 7), sp);
                hs[i] = tw::move_y(w, xs[i], static_cast<float>((k + 3) % 7), sp);
                if (k % 20 == 0) (void)tw::retarget(w, hs[i], s::Vec3{0, static_cast<float>(k % 9), 0}, false);
            } else {
                switch (i % 4) {
                    case 0: hs[i] = tw::move(w, xs[i], {static_cast<float>(k % 5), 0, 0}, sp); break;
                    case 1: hs[i] = tw::rotate_euler(w, xs[i], {0, static_cast<float>(k % 360), 0}, sp); break;
                    case 2: hs[i] = tw::scale(w, xs[i], {2, 2, 2}, sp); break;
                    default: hs[i] = tw::field(w, xs[i], tw::bind(&TweenTestBody::speed), tw::value(k % 9), sp); break;
                }
            }
            if (moves) added += alloc_now() - before;
            if (i % 7 == 0) (void)tw::control(w, hs[i], tw::Control::Pause);
            if (i % 11 == 0) (void)tw::control(w, hs[i], tw::Control::Kill);
            if (i % 13 == 0) (void)tw::control(w, hs[i], tw::Control::Seek, 0.1);
            if (i % 10 == 8) {
                // more records than the four inline ones
                for (int n = 0; n < 3; ++n) {
                    (void)tw::control(w, hs[i], tw::Control::Kill);
                    hs[i] = tw::move(w, xs[i], {1, 1, 1}, sp);
                }
            }
        }
        step();
        tw::take_events(w, list_events);
        list_seen += list_events.size();
        reader.each([&](const tw::Event&) { ++seen; });
    };
    for (int k = 0; k < 400; ++k) cycle(k);
    engine = 0;
    added = 0;
    std::vector<std::size_t> ev_cap(xs.size(), 0), fld_cap(xs.size(), 0), fsp_cap(xs.size(), 0), ch_cap(xs.size(), 0), csp_cap(xs.size(), 0);
    std::vector<std::uint8_t> had_ev(xs.size(), 0), had_fld(xs.size(), 0), had_fsp(xs.size(), 0), had_ch(xs.size(), 0), had_csp(xs.size(), 0);
    std::uint64_t buffer_growth = 0;
    auto watch_cycle = [&](int k) {
        for (std::size_t i = 0; i < xs.size(); ++i) {
            if (const auto* ev = w.get_read<tw::TweenEvents>(xs[i])) { had_ev[i] = 1; ev_cap[i] = ev->events.capacity(); }
            else { had_ev[i] = 0; ev_cap[i] = 0; }
            if (const auto* fl = w.get_read<tw::TweenFields>(xs[i])) { had_fld[i] = 1; fld_cap[i] = fl->tracks.capacity(); }
            else { had_fld[i] = 0; fld_cap[i] = 0; }
            if (const auto* fs = w.get_read<tw::TweenFieldSpecs>(xs[i])) { had_fsp[i] = 1; fsp_cap[i] = fs->specs.capacity(); }
            else { had_fsp[i] = 0; fsp_cap[i] = 0; }
            if (const auto* ch = w.get_read<tw::TweenChannels>(xs[i])) { had_ch[i] = 1; ch_cap[i] = ch->tracks.capacity(); }
            else { had_ch[i] = 0; ch_cap[i] = 0; }
            if (const auto* cs = w.get_read<tw::TweenChannelSpecs>(xs[i])) { had_csp[i] = 1; csp_cap[i] = cs->specs.capacity(); }
            else { had_csp[i] = 0; csp_cap[i] = 0; }
        }
        cycle(k);
        for (std::size_t i = 0; i < xs.size(); ++i) {
            if (had_ev[i] != 0)
                if (const auto* ev = w.get_read<tw::TweenEvents>(xs[i]); ev != nullptr && ev->events.capacity() > ev_cap[i])
                    buffer_growth += ev->events.capacity() - ev_cap[i];
            if (had_fld[i] != 0)
                if (const auto* fl = w.get_read<tw::TweenFields>(xs[i]); fl != nullptr && fl->tracks.capacity() > fld_cap[i])
                    buffer_growth += fl->tracks.capacity() - fld_cap[i];
            if (had_fsp[i] != 0)
                if (const auto* fs = w.get_read<tw::TweenFieldSpecs>(xs[i]); fs != nullptr && fs->specs.capacity() > fsp_cap[i])
                    buffer_growth += fs->specs.capacity() - fsp_cap[i];
            if (had_ch[i] != 0)
                if (const auto* ch = w.get_read<tw::TweenChannels>(xs[i]); ch != nullptr && ch->tracks.capacity() > ch_cap[i])
                    buffer_growth += ch->tracks.capacity() - ch_cap[i];
            if (had_csp[i] != 0)
                if (const auto* cs = w.get_read<tw::TweenChannelSpecs>(xs[i]); cs != nullptr && cs->specs.capacity() > csp_cap[i])
                    buffer_growth += cs->specs.capacity() - csp_cap[i];
        }
    };
    jage::test_alloc::start();
    for (int k = 400; k < 800; ++k) watch_cycle(k);
    std::size_t removed = 0, removable = 0;
    for (std::size_t i = 7; i < xs.size(); i += 10) removable += i % 7 != 0 || i % 11 == 0 ? 1u : 0u;  // a paused track stays unless killed
    for (std::size_t i = 7; i < xs.size(); i += 10)
        removed += !w.has<tw::TweenPosition>(xs[i]) && !w.has<tw::TweenRotation>(xs[i]) && !w.has<tw::TweenScale>(xs[i]) && !w.has<tw::TweenChannels>(xs[i]) &&
                   !w.has<tw::TweenFields>(xs[i]) && !w.has<tw::TweenPositionSpec>(xs[i]) && !w.has<tw::TweenRotationSpec>(xs[i]) &&
                   !w.has<tw::TweenScaleSpec>(xs[i]) && !w.has<tw::TweenChannelSpecs>(xs[i]) && !w.has<tw::TweenFieldSpecs>(xs[i]) ? 1u : 0u;
    for (int k = 800; k < 900; ++k) watch_cycle(k);
    const std::uint64_t total_allocs = jage::test_alloc::stop().count;
    const std::uint64_t tween = total_allocs - engine - added;
    std::printf("tween allocations after warm-up over 500 steps: %llu, buffer capacity growth: %llu (list events %llu, reader events %llu; World::playback around them: %llu; World::add of %zu first starts: %llu)\n",
                static_cast<unsigned long long>(tween), static_cast<unsigned long long>(buffer_growth), static_cast<unsigned long long>(list_seen), static_cast<unsigned long long>(seen),
                static_cast<unsigned long long>(engine), xs.size() / 10, static_cast<unsigned long long>(added));
    JAGE_CHECK(tween == 0 && buffer_growth == 0 && removed == removable && list_seen > 0 && seen > 0);
    // what the engine's phase machinery allocates around it, reported (ecs::run_systems builds its access lists per phase)
    std::vector<e::SystemDesc> sys = tw::detail::phase_systems(st);
    for (int k = 0; k < 5; ++k) { w.advance_tick(); e::run_systems(w, sys); w.playback(); }
    jage::test_alloc::start();
    for (int k = 0; k < 50; ++k) { w.advance_tick(); e::run_systems(w, sys); w.playback(); }
    const std::uint64_t phase_allocs = jage::test_alloc::stop().count;
    std::printf("run_systems around the three tween systems: %.1f allocations per step\n", static_cast<double>(phase_allocs) / 50.0);
}

// --- channels (R4) -------------------------------------------------------------------------------------------------------

// Axis masks on position, scale and rotation: MoveX and MoveY compose and land on both targets; unmasked axes are never written.
JAGE_TEST(channels, axis_mask_composes_move_x_and_move_y_and_leaves_unmasked_axes_untouched) {
    Fixture fx;
    const e::Entity x = fx.make({1, 2, 3});
    tw::Spec sx = linear(0.5);
    sx.watched = true;
    tw::Spec sy;
    sy.duration = 1.0;
    sy.ease = tw::Ease::OutQuad;
    sy.watched = true;
    const tw::Handle hx = tw::move_x(fx.w, x, 10, sx);
    const tw::Handle hy = tw::move_y(fx.w, x, 20, sy);
    JAGE_CHECK(hx.valid() && hy.valid() && hx.serial != hy.serial && tw::alive(fx.w, hx) && tw::alive(fx.w, hy));
    // Modify unmasked Z mid-flight and confirm neither MoveX nor MoveY overwrites it; verify closed-form X and Y every step.
    std::size_t closed_ok = 0;
    for (int k = 1; k <= 30; ++k) {
        if (k == 7) fx.w.get<Transform>(x)->position.z = 99.5f;
        fx.s.run(1);
        const float exp_x = k <= 15 ? 1.0f + 9.0f * (static_cast<float>(k) / 15.0f) : 10.0f;
        const float ey = tw::evaluate(tw::Ease::OutQuad, static_cast<double>(k) / 30.0);
        const float exp_y = k < 30 ? 2.0f + 18.0f * ey : 20.0f;
        const float exp_z = k < 7 ? 3.0f : 99.5f;
        const s::Vec3 p = fx.t(x).position;
        if (std::fabs(p.x - exp_x) <= 1e-4f && std::fabs(p.y - exp_y) <= 1e-4f && p.z == exp_z) ++closed_ok;
    }
    JAGE_CHECK(closed_ok == 30 && same(fx.t(x).position, {10, 20, 99.5f}) && !tw::alive(fx.w, hx) && !tw::alive(fx.w, hy));
    std::vector<tw::EventEntry> evs;
    tw::take_events(fx.w, evs);
    JAGE_CHECK(evs.size() == 2 && evs[0].kind == tw::TweenEventKind::Completed && evs[1].kind == tw::TweenEventKind::Completed);

    // Three concurrent axes (X, Y, Z) plus partial overlap replacement preserving disjoint axes.
    const e::Entity m = fx.make({0, 0, 0});
    const tw::Handle mx = tw::move_x(fx.w, m, 3, linear(0.5));
    const tw::Handle my = tw::move_y(fx.w, m, 6, linear(0.5));
    const tw::Handle mz = tw::move_z(fx.w, m, 9, linear(0.5));
    JAGE_CHECK(tw::alive(fx.w, mx) && tw::alive(fx.w, my) && tw::alive(fx.w, mz));
    // Replacing XY kills mx and my while keeping mz alive.
    tw::Spec sxy = linear(0.5);
    sxy.axis_mask = tw::kAxisXY;
    const tw::Handle mxy = tw::move(fx.w, m, {12, 15, 999}, sxy);
    JAGE_CHECK(!tw::alive(fx.w, mx) && !tw::alive(fx.w, my) && tw::alive(fx.w, mz) && tw::alive(fx.w, mxy));
    fx.s.run(15);
    JAGE_CHECK(same(fx.t(m).position, {12, 15, 9}));

    // Scale X + Scale Y leave Z untouched.
    const e::Entity sc = fx.make();
    fx.w.get<Transform>(sc)->scale = {1, 1, 5};
    (void)tw::scale_x(fx.w, sc, 4, linear(0.5));
    (void)tw::scale_y(fx.w, sc, 7, linear(0.5));
    fx.s.run(15);
    JAGE_CHECK(same(fx.t(sc).scale, {4, 7, 5}));

    // Rotation Euler X + Rotation Euler Y compose and leave Z untouched.
    const e::Entity rot = fx.make();
    tw::Spec rx = linear(0.5), ry = linear(0.5);
    rx.axis_mask = tw::kAxisX;
    ry.axis_mask = tw::kAxisY;
    (void)tw::rotate_euler(fx.w, rot, {45, 0, 0}, rx);
    (void)tw::rotate_euler(fx.w, rot, {0, 90, 0}, ry);
    fx.s.run(15);
    const s::Vec3 deg = tw::detail::quat_euler(fx.t(rot).rotation);
    JAGE_CHECK(near3(deg, {45, 90, 0}, 1e-3f));

    // Invalid axis mask 0 is refused with one Error.
    const std::uint64_t n = errors();
    tw::Spec bad = linear(0.5);
    bad.axis_mask = 0;
    JAGE_CHECK(!tw::move(fx.w, x, {1, 1, 1}, bad).valid() && errors() == n + 1);
}

// World-space move, rotation and scale under moving, rotating and scaled parents reach exact world targets.
JAGE_TEST(channels, world_space_move_under_moving_parent_reaches_exact_world_target) {
    Fixture fx;
    const e::Entity parent = fx.make({0, 0, 0});
    const e::Entity child = fx.make({2, 0, 0});
    JAGE_CHECK(e::set_parent(fx.w, child, parent));
    // Parent moves (0,0,0) -> (50, 20, -10) and rotates 0 -> 90 deg about Y while child moves in world space to (10, 5, -4).
    (void)tw::move(fx.w, parent, {50, 20, -10}, linear(0.5));
    (void)tw::rotate_euler(fx.w, parent, {0, 90, 0}, linear(0.5));
    tw::Spec ws = linear(0.5);
    ws.space = tw::Space::World;
    const tw::Handle hc = tw::move(fx.w, child, {10, 5, -4}, ws);
    JAGE_CHECK(hc.valid());
    std::size_t steps_ok = 0;
    for (int k = 1; k <= 15; ++k) {
        fx.s.run(1);
        const float f = static_cast<float>(k) / 15.0f;
        const s::Vec3 exp_w{2.0f + (10.0f - 2.0f) * f, 5.0f * f, -4.0f * f};
        const s::Vec3 got_w = jage::scene::world_matrix(fx.w, child).transform_point({0, 0, 0});
        if (near3(got_w, exp_w, 1e-4f)) ++steps_ok;
    }
    JAGE_CHECK(steps_ok == 15 && !tw::alive(fx.w, hc));
    const s::Vec3 final_w = jage::scene::world_matrix(fx.w, child).transform_point({0, 0, 0});
    JAGE_CHECK(near3(final_w, {10, 5, -4}, 1e-4f));
    const auto* ltw = fx.w.get_read<jage::scene::LocalToWorld>(child);
    JAGE_CHECK(ltw != nullptr && near3(ltw->position(), {10, 5, -4}, 1e-4f));

    // World-space rotation and scale under a scaled and rotating parent, plus 3-level world-space grandchild.
    const e::Entity gp = fx.make({5, 0, 0});
    const e::Entity p2 = fx.make({3, 0, 0});
    const e::Entity gc = fx.make({1, 0, 0});
    fx.w.get<Transform>(gp)->scale = {2, 2, 2};
    JAGE_CHECK(e::set_parent(fx.w, p2, gp) && e::set_parent(fx.w, gc, p2));
    tw::Spec ws_gp = linear(0.5), ws_p2 = linear(0.5), ws_gc = linear(0.5);
    ws_gp.space = tw::Space::World;
    ws_p2.space = tw::Space::World;
    ws_gc.space = tw::Space::World;
    (void)tw::move(fx.w, gp, {20, 0, 0}, ws_gp);
    (void)tw::move(fx.w, p2, {30, 10, 0}, ws_p2);
    (void)tw::move(fx.w, gc, {-7, 12, 4}, ws_gc);
    (void)tw::scale(fx.w, p2, {6, 4, 2}, ws_p2);
    (void)tw::rotate_euler(fx.w, p2, {0, 60, 0}, ws_p2);
    fx.s.run(15);
    JAGE_CHECK(near3(jage::scene::world_matrix(fx.w, gp).transform_point({0, 0, 0}), {20, 0, 0}, 1e-4f));
    JAGE_CHECK(near3(jage::scene::world_matrix(fx.w, p2).transform_point({0, 0, 0}), {30, 10, 0}, 1e-4f));
    JAGE_CHECK(near3(jage::scene::world_matrix(fx.w, gc).transform_point({0, 0, 0}), {-7, 12, 4}, 1e-4f));
    JAGE_CHECK(near3(fx.t(p2).scale, {3, 2, 1}, 1e-4f));
    JAGE_CHECK(quat_angle(fx.t(p2).rotation, tw::detail::euler_quat(0, 60, 0)) < 1e-4);

    // After keep window + sweep, TweenWorldSpace and TweenWorldDriver are removed cleanly.
    fx.s.run(tw::kDefaultKeepSteps + 3 * tw::kSweepEvery);
    e::QueryDesc qd;
    qd.any = {e::type_id<tw::TweenWorldSpace>(), e::type_id<tw::TweenWorldDriver>()};
    qd.include_disabled = true;
    e::Query q(fx.w, qd);
    JAGE_CHECK(q.chunks().empty());
}

// Explicit start value (FromTo) on position, scale, rotation, Euler and field, with delay, relative, axis mask and queue.
JAGE_TEST(channels, from_to_starts_from_explicit_value_on_every_lane) {
    Fixture fx;
    const e::Entity x = fx.make({99, 88, 77});
    fx.w.get<TweenTestBody>(x)->speed = 42.0f;
    const tw::Handle hp = tw::move_from_to(fx.w, x, {10, 20, 30}, {40, 50, 60}, linear(0.5));
    const tw::Handle hs = tw::scale_from_to(fx.w, x, {2, 2, 2}, {5, 8, 11}, linear(0.5));
    const tw::Handle hr = tw::rotate_euler_from_to(fx.w, x, {0, 30, 0}, {0, 120, 0}, linear(0.5));
    const tw::Handle hf = tw::field_from_to(fx.w, x, tw::bind(&TweenTestBody::speed), tw::value(5), tw::value(20), linear(0.5));
    JAGE_CHECK(hp.valid() && hs.valid() && hr.valid() && hf.valid());
    // Immediate start placement when delay == 0.
    JAGE_CHECK(same(fx.t(x).position, {10, 20, 30}) && same(fx.t(x).scale, {2, 2, 2}) && fx.w.get_read<TweenTestBody>(x)->speed == 5.0f);
    fx.s.run(5);
    JAGE_CHECK(near3(fx.t(x).position, {20, 30, 40}, 1e-4f) && near3(fx.t(x).scale, {3, 4, 5}, 1e-4f));
    JAGE_CHECK(std::fabs(fx.w.get_read<TweenTestBody>(x)->speed - 10.0f) <= 1e-4f);
    JAGE_CHECK(quat_angle(fx.t(x).rotation, tw::detail::euler_quat(0, 60, 0)) < 1e-4);
    fx.s.run(10);
    JAGE_CHECK(same(fx.t(x).position, {40, 50, 60}) && same(fx.t(x).scale, {5, 8, 11}) && fx.w.get_read<TweenTestBody>(x)->speed == 20.0f);
    JAGE_CHECK(quat_angle(fx.t(x).rotation, tw::detail::euler_quat(0, 120, 0)) < 1e-4);

    // FromTo with delay holds existing transform until delay ends, then starts at explicit from.
    const e::Entity y = fx.make({7, 8, 9});
    tw::Spec del = linear(0.5);
    del.delay = 0.2;
    (void)tw::move_from_to(fx.w, y, {100, 0, 0}, {130, 0, 0}, del);
    JAGE_CHECK(same(fx.t(y).position, {7, 8, 9}));
    fx.s.run(5);
    JAGE_CHECK(same(fx.t(y).position, {7, 8, 9}));
    fx.s.run(1);
    JAGE_CHECK(same(fx.t(y).position, {100, 0, 0}));
    fx.s.run(15);
    JAGE_CHECK(same(fx.t(y).position, {130, 0, 0}));

    // FromTo with quaternion rotate and via StartRecord enqueue.
    const e::Entity qent = fx.make();
    const s::Quat qfrom = tw::detail::euler_quat(0, 90, 0);
    const s::Quat qto = tw::detail::euler_quat(0, 180, 0);
    (void)tw::rotate_from_to(fx.w, qent, qfrom, qto, linear(0.5));
    JAGE_CHECK(quat_angle(fx.t(qent).rotation, qfrom) < 1e-5);
    fx.s.run(15);
    JAGE_CHECK(quat_angle(fx.t(qent).rotation, qto) < 1e-5);

    // Setting both from and from_to is refused with one Error.
    const std::uint64_t n = errors();
    tw::Spec clash = linear(0.5);
    clash.from = true;
    clash.from_to = true;
    JAGE_CHECK(!tw::move(fx.w, x, {1, 2, 3}, clash).valid() && errors() == n + 1);
}

// Retarget keeps the value continuous within 1e-6 at the step of the call, with and without restarting the clock.
JAGE_TEST(channels, retarget_keeps_value_continuous_within_1e_6_with_and_without_clock_restart) {
    Fixture fx;
    // 1. Position without clock restart (OutQuad): evaluate continuity right at the call and exact closed-form arrival.
    const e::Entity a = fx.make({0, 0, 0});
    tw::Spec sq;
    sq.duration = 1.0;
    sq.ease = tw::Ease::OutQuad;
    const tw::Handle ha = tw::move(fx.w, a, {10, 0, 0}, sq);
    fx.s.run(15);  // t = 0.5, OutQuad(0.5) = 0.75, pos = (7.5, 0, 0)
    const s::Vec3 before_a = fx.t(a).position;
    jage::core::LoopTime ph_before, ph_after;
    JAGE_CHECK(tw::phase(fx.w, ha, ph_before));
    JAGE_CHECK(tw::retarget(fx.w, ha, s::Vec3{20, 4, -2}, false));
    JAGE_CHECK(tw::phase(fx.w, ha, ph_after) && ph_after == ph_before);
    const auto* pa = fx.w.get_read<tw::TweenPosition>(a);
    const s::Vec3 eval_a = tw::detail::vec_at(pa->clock, pa->from, pa->to, tw::detail::point_at(pa->clock, pa->clock.phase));
    JAGE_CHECK(near3(eval_a, before_a, 1e-6f));
    fx.s.run(1);  // step 16: smooth continuation from before_a toward (20, 4, -2)
    const float e16 = tw::evaluate(tw::Ease::OutQuad, 16.0 / 30.0);
    const s::Vec3 exp16{before_a.x + (20.0f - before_a.x) * ((e16 - 0.75f) / 0.25f),
                        before_a.y + (4.0f - before_a.y) * ((e16 - 0.75f) / 0.25f),
                        before_a.z + (-2.0f - before_a.z) * ((e16 - 0.75f) / 0.25f)};
    JAGE_CHECK(near3(fx.t(a).position, exp16, 1e-4f));
    fx.s.run(14);  // finishes on step 30 (original clock)
    JAGE_CHECK(!tw::alive(fx.w, ha) && same(fx.t(a).position, {20, 4, -2}));

    // 2. Position WITH clock restart: phase resets to 0, continuous within 1e-6, runs full 30 steps from call.
    const e::Entity b = fx.make({0, 0, 0});
    const tw::Handle hb = tw::move(fx.w, b, {30, 0, 0}, linear(1.0));
    fx.s.run(10);  // pos = (10, 0, 0)
    const s::Vec3 before_b = fx.t(b).position;
    JAGE_CHECK(tw::retarget(fx.w, hb, s::Vec3{40, 15, 0}, true));
    JAGE_CHECK(tw::phase(fx.w, hb, ph_after) && ph_after == (jage::core::LoopTime{}));
    const auto* pb = fx.w.get_read<tw::TweenPosition>(b);
    const s::Vec3 eval_b = tw::detail::vec_at(pb->clock, pb->from, pb->to, tw::detail::point_at(pb->clock, pb->clock.phase));
    JAGE_CHECK(near3(eval_b, before_b, 1e-6f));
    fx.s.run(29);
    JAGE_CHECK(tw::alive(fx.w, hb));
    fx.s.run(1);
    JAGE_CHECK(!tw::alive(fx.w, hb) && same(fx.t(b).position, {40, 15, 0}));

    // 3. Quaternion rotate retarget without clock restart: continuous within 1e-6 rad and lands on new target.
    const e::Entity r = fx.make();
    const tw::Handle hr = tw::rotate(fx.w, r, tw::detail::euler_quat(0, 90, 0), linear(1.0));
    fx.s.run(15);  // halfway: 45 deg about Y
    const s::Quat q_before = fx.t(r).rotation;
    const s::Quat q_new = tw::detail::euler_quat(0, 150, 0);
    JAGE_CHECK(tw::retarget(fx.w, hr, q_new, false));
    const auto* pr = fx.w.get_read<tw::TweenRotation>(r);
    const s::Quat q_eval = tw::detail::rotation_at(*pr, tw::detail::point_at(pr->clock, pr->clock.phase));
    JAGE_CHECK(quat_angle(q_eval, q_before) < 1e-6);
    fx.s.run(15);
    JAGE_CHECK(!tw::alive(fx.w, hr) && quat_angle(fx.t(r).rotation, q_new) < 1e-5);

    // 4. Field retarget + MoveY channel track retarget + CommandBuffer retarget.
    const e::Entity f = fx.make({1, 2, 3});
    const tw::Handle hf = tw::field(fx.w, f, tw::bind(&TweenTestBody::mass), tw::value(10), linear(1.0));
    const tw::Handle hmx = tw::move_x(fx.w, f, 10, linear(1.0));
    const tw::Handle hmy = tw::move_y(fx.w, f, 12, linear(1.0));
    fx.s.run(15);  // mass = 5, y = 7
    const double mass_before = fx.w.get_read<TweenTestBody>(f)->mass;
    const float y_before = fx.t(f).position.y;
    JAGE_CHECK(tw::retarget(fx.w, hf, tw::value(25), false));
    JAGE_CHECK(tw::retarget(fx.w, hmy, s::Vec3{0, 32, 0}, false));
    const auto* ch = fx.w.get_read<tw::TweenChannels>(f);
    const s::Vec3 ch_eval = tw::detail::vec_at(ch->tracks[0].clock, {ch->tracks[0].from.x, ch->tracks[0].from.y, ch->tracks[0].from.z},
                                               {ch->tracks[0].to.x, ch->tracks[0].to.y, ch->tracks[0].to.z},
                                               tw::detail::point_at(ch->tracks[0].clock, ch->tracks[0].clock.phase));
    JAGE_CHECK(std::fabs(ch_eval.y - y_before) <= 1e-6f);
    const auto* fl = fx.w.get_read<tw::TweenFields>(f);
    const auto pf = tw::detail::point_at(fl->tracks[0].clock, fl->tracks[0].clock.phase);
    const double f_eval = fl->tracks[0].from[0] + (fl->tracks[0].to[0] - fl->tracks[0].from[0]) * static_cast<double>(pf.eased);
    JAGE_CHECK(std::fabs(f_eval - mass_before) <= 1e-6);
    fx.s.run(15);
    JAGE_CHECK(!tw::alive(fx.w, hf) && !tw::alive(fx.w, hmx) && !tw::alive(fx.w, hmy));
    JAGE_CHECK(std::fabs(fx.w.get_read<TweenTestBody>(f)->mass - 25.0) <= 1e-9 && same(fx.t(f).position, {10, 32, 3}));

    // CommandBuffer retarget and bad-input errors.
    const e::Entity j = fx.make({0, 0, 0});
    const tw::Handle hj = tw::move(fx.w, j, {10, 0, 0}, linear(1.0));
    fx.s.run(10);
    tw::retarget(fx.w.commands(), hj, s::Vec3{30, 0, 0}, false);
    fx.s.run(20);
    JAGE_CHECK(!tw::alive(fx.w, hj) && same(fx.t(j).position, {30, 0, 0}));
    const tw::Handle hlive = tw::move(fx.w, j, {50, 0, 0}, linear(1.0));
    const std::uint64_t n = errors();
    JAGE_CHECK(!tw::retarget(fx.w, hlive, s::Vec3{std::nanf(""), 0, 0}, false) && errors() == n + 1);
    JAGE_CHECK(!tw::retarget(fx.w, hlive, s::Quat{0, 0, 0, 1}, false) && errors() == n + 2);
}

// End delay and per-loop delay: closed-form step counts, held values, events, Seek and negative-time-scale refusal.
JAGE_TEST(channels, end_delay_and_loop_delay_follow_closed_form_step_counts) {
    Fixture fx;
    // 1. End delay: duration 0.5 s (15 steps) + end_delay 0.2 s (6 steps) = 21 steps total; value lands at step 15, Completed fires at step 21.
    const e::Entity a = fx.make({0, 0, 0});
    tw::Spec se = linear(0.5);
    se.end_delay = 0.2;
    se.watched = true;
    const tw::Handle ha = tw::move(fx.w, a, {15, 0, 0}, se);
    std::vector<tw::EventEntry> evs;
    fx.s.run(15);
    tw::take_events(fx.w, evs);
    JAGE_CHECK(same(fx.t(a).position, {15, 0, 0}) && tw::alive(fx.w, ha) && evs.empty());
    fx.s.run(5);
    tw::take_events(fx.w, evs);
    JAGE_CHECK(same(fx.t(a).position, {15, 0, 0}) && tw::alive(fx.w, ha) && evs.empty());
    fx.s.run(1);  // step 21
    tw::take_events(fx.w, evs);
    JAGE_CHECK(same(fx.t(a).position, {15, 0, 0}) && !tw::alive(fx.w, ha) && evs.size() == 1 && evs[0].kind == tw::TweenEventKind::Completed);

    // 2. Per-loop delay across Restart, Yoyo and Incremental: 3 loops * 15 steps + 2 * 6 loop_delay steps + 3 end_delay steps = 60 steps.
    const e::Entity r = fx.make({0, 0, 0}), y = fx.make({0, 0, 0}), inc = fx.make({0, 0, 0});
    tw::Spec sl = linear(0.5);
    sl.loops = 3;
    sl.loop_delay = 0.2;
    sl.end_delay = 0.1;
    sl.watched = true;
    sl.loop = tw::Loop::Restart;
    const tw::Handle hr = tw::move(fx.w, r, {15, 0, 0}, sl);
    sl.loop = tw::Loop::Yoyo;
    const tw::Handle hy = tw::move(fx.w, y, {15, 0, 0}, sl);
    sl.loop = tw::Loop::Incremental;
    const tw::Handle hi = tw::move(fx.w, inc, {15, 0, 0}, sl);
    // Step 15: loop 0 ends at 15, LoopDone(1) fires for all three, enters 6-step loop delay.
    fx.s.run(15);
    tw::take_events(fx.w, evs);
    JAGE_CHECK(evs.size() == 3 && same(fx.t(r).position, {15, 0, 0}) && same(fx.t(y).position, {15, 0, 0}) && same(fx.t(inc).position, {15, 0, 0}));
    for (const tw::EventEntry& ev : evs) JAGE_CHECK(ev.kind == tw::TweenEventKind::LoopDone && ev.loop == 1);
    // Steps 16..20: holding at loop 0's end value.
    fx.s.run(5);
    JAGE_CHECK(same(fx.t(r).position, {15, 0, 0}) && same(fx.t(y).position, {15, 0, 0}) && same(fx.t(inc).position, {15, 0, 0}));
    // Step 21: loop 1 begins (Restart resets to 0, Yoyo starts at 15, Incremental starts at 15).
    fx.s.run(1);
    JAGE_CHECK(same(fx.t(r).position, {0, 0, 0}) && same(fx.t(y).position, {15, 0, 0}) && same(fx.t(inc).position, {15, 0, 0}));
    // Step 36 (+15): loop 1 ends (Restart -> 15, Yoyo -> 0, Incremental -> 30), LoopDone(2) fires.
    fx.s.run(15);
    tw::take_events(fx.w, evs);
    JAGE_CHECK(evs.size() == 3 && same(fx.t(r).position, {15, 0, 0}) && same(fx.t(y).position, {0, 0, 0}) && same(fx.t(inc).position, {30, 0, 0}));
    // Steps 37..42 (+6): loop delay, then loop 2 begins; steps 43..57 (+15): loop 2 finishes; steps 58..60 (+3): end delay completes!
    fx.s.run(23);  // step 59: still holding in end_delay
    JAGE_CHECK(tw::alive(fx.w, hr) && tw::alive(fx.w, hy) && tw::alive(fx.w, hi));
    JAGE_CHECK(same(fx.t(r).position, {15, 0, 0}) && same(fx.t(y).position, {15, 0, 0}) && same(fx.t(inc).position, {45, 0, 0}));
    fx.s.run(1);  // step 60: Completed fires for all three
    tw::take_events(fx.w, evs);
    JAGE_CHECK(!tw::alive(fx.w, hr) && !tw::alive(fx.w, hy) && !tw::alive(fx.w, hi) && evs.size() == 3);
    for (const tw::EventEntry& ev : evs) JAGE_CHECK(ev.kind == tw::TweenEventKind::Completed);

    // 3. Zero duration with end_delay writes end immediately and fires Completed after end_delay steps.
    const e::Entity z = fx.make({0, 0, 0});
    tw::Spec zd = linear(0);
    zd.end_delay = 0.2;
    zd.watched = true;
    const tw::Handle hz = tw::move(fx.w, z, {7, 8, 9}, zd);
    JAGE_CHECK(hz.valid() && same(fx.t(z).position, {7, 8, 9}) && tw::alive(fx.w, hz));
    fx.s.run(5);
    JAGE_CHECK(tw::alive(fx.w, hz));
    fx.s.run(1);
    tw::take_events(fx.w, evs);
    JAGE_CHECK(!tw::alive(fx.w, hz) && evs.size() == 1 && evs[0].kind == tw::TweenEventKind::Completed);

    // 4. Seek into loop_delay and end_delay, plus negative delay / negative time_scale errors.
    const e::Entity sk = fx.make({0, 0, 0});
    tw::Spec ssk = linear(0.5);
    ssk.loops = 2;
    ssk.loop_delay = 0.2;
    ssk.end_delay = 0.2;
    const tw::Handle hsk = tw::move(fx.w, sk, {10, 0, 0}, ssk);
    JAGE_CHECK(tw::control(fx.w, hsk, tw::Control::Seek, 0.6));  // inside loop_delay (0.5..0.7)
    JAGE_CHECK(same(fx.t(sk).position, {10, 0, 0}) && tw::alive(fx.w, hsk));
    JAGE_CHECK(tw::control(fx.w, hsk, tw::Control::Seek, 1.3));  // inside end_delay (1.2..1.4)
    JAGE_CHECK(same(fx.t(sk).position, {10, 0, 0}) && tw::alive(fx.w, hsk));
    JAGE_CHECK(tw::control(fx.w, hsk, tw::Control::Seek, 1.5));  // past end_delay -> completes
    JAGE_CHECK(!tw::alive(fx.w, hsk));

    const std::uint64_t n = errors();
    tw::Spec bad = linear(0.5);
    bad.loop_delay = -0.1;
    JAGE_CHECK(!tw::move(fx.w, sk, {1, 0, 0}, bad).valid() && errors() == n + 1);
    bad = linear(0.5);
    bad.end_delay = -0.1;
    JAGE_CHECK(!tw::move(fx.w, sk, {1, 0, 0}, bad).valid() && errors() == n + 2);
    bad = linear(0.5);
    bad.end_delay = 0.2;
    bad.time_scale = -1.0;
    JAGE_CHECK(!tw::move(fx.w, sk, {1, 0, 0}, bad).valid() && errors() == n + 3);
}

// Snapshot at step 400 with channels, world-space parents, FromTo, retarget and delays continues identically.
JAGE_TEST(channels, snapshot_with_channels_continues_identically) {
    auto drive_channels = [](e::World& w, const std::vector<e::Entity>& xs, std::uint64_t step) {
        for (std::size_t i = 0; i < xs.size(); ++i) {
            if ((i * 7 + step) % 23 != 0) continue;
            auto rng = jage::core::Rng::stream(1126, "chan-snap", i, step);
            tw::Spec sp;
            sp.duration = 0.2 + rng.uniform() * 0.5;
            sp.ease = static_cast<tw::Ease>(rng.below(tw::kEaseCount));
            sp.loops = 2;
            sp.loop_delay = 0.1;
            sp.end_delay = 0.1;
            const float x = static_cast<float>(rng.uniform(-5, 5)), y = static_cast<float>(rng.uniform(-5, 5));
            if (i % 3 == 0) {
                (void)tw::move_x(w, xs[i], x, sp);
                (void)tw::move_y(w, xs[i], y, sp);
            } else if (i % 3 == 1) {
                sp.space = tw::Space::World;
                (void)tw::move(w, xs[i], {x, y, 0}, sp);
            } else {
                const tw::Handle h = tw::move_from_to(w, xs[i], {0, 0, 0}, {x, y, 1}, sp);
                if (step % 2 == 0) (void)tw::retarget(w, h, s::Vec3{-x, y, 2}, false);
            }
        }
    };
    std::vector<std::uint64_t> straight;
    std::vector<std::uint8_t> bytes;
    {
        Fixture fx;
        std::vector<e::Entity> xs;
        for (int i = 0; i < 60; ++i) xs.push_back(fx.make({static_cast<float>(i), 0, 0}));
        for (std::size_t i = 1; i < xs.size(); i += 3) (void)e::set_parent(fx.w, xs[i], xs[i - 1]);
        for (std::uint64_t k = 1; k <= 450; ++k) {
            drive_channels(fx.w, xs, k);
            fx.s.run(1);
            if (k == 400) {
                std::string error;
                JAGE_CHECK(sim::capture(fx.s, nullptr, bytes, error));
            }
            if (k > 400) straight.push_back(e::world_hash(fx.w));
        }
    }
    std::string error;
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (snap == nullptr) return;
    e::World w;
    sim::Simulation s(w, 30);
    JAGE_CHECK(sim::restore(snap, s, nullptr, error));
    std::vector<e::Entity> xs;
    e::QueryDesc qd;
    qd.all = {e::type_id<TweenTestBody>()};
    e::Query q(w, qd);
    for (e::ChunkView& v : q.chunks()) for (const e::Entity ent : v.entities()) xs.push_back(ent);
    std::sort(xs.begin(), xs.end(), [](e::Entity a, e::Entity b) { return a.id() < b.id(); });
    std::size_t equal = 0;
    for (std::uint64_t k = 401; k <= 450; ++k) {
        drive_channels(w, xs, k);
        s.run(1);
        equal += e::world_hash(w) == straight[static_cast<std::size_t>(k - 401)] ? 1u : 0u;
    }
    JAGE_CHECK(equal == 50);
}

// Masked Euler rotation past +/-90 degrees on X follows its axis without mirroring, both alone and composed with Y.
JAGE_TEST(channels, a_masked_euler_rotation_past_ninety_degrees_follows_its_axis) {
    constexpr double kPi = 3.14159265358979323846;
    Fixture fx;
    const e::Entity a = fx.make();
    tw::Spec sx = linear(0.5);
    sx.axis_mask = tw::kAxisX;
    const tw::Handle hx = tw::rotate_euler(fx.w, a, {180, 0, 0}, sx);
    JAGE_CHECK(hx.valid());
    std::size_t steps_ok = 0;
    for (int k = 1; k <= 15; ++k) {
        fx.s.run(1);
        const s::Quat exp = tw::detail::quat_axis_angle({1, 0, 0}, (12.0 * static_cast<double>(k)) * kPi / 180.0);
        if (quat_angle(fx.t(a).rotation, exp) < 1e-5) ++steps_ok;
    }
    JAGE_CHECK(steps_ok == 15 && !tw::alive(fx.w, hx));
    JAGE_CHECK(quat_angle(fx.t(a).rotation, tw::detail::quat_axis_angle({1, 0, 0}, kPi)) < 1e-5);

    const e::Entity b = fx.make();
    tw::Spec sy = linear(0.5);
    sy.axis_mask = tw::kAxisY;
    const tw::Handle hbx = tw::rotate_euler(fx.w, b, {150, 0, 0}, sx);
    const tw::Handle hby = tw::rotate_euler(fx.w, b, {0, 90, 0}, sy);
    JAGE_CHECK(hbx.valid() && hby.valid());
    fx.s.run(15);
    JAGE_CHECK(!tw::alive(fx.w, hbx) && !tw::alive(fx.w, hby));
    JAGE_CHECK(quat_angle(fx.t(b).rotation, tw::detail::euler_quat(150, 90, 0)) < 1e-4);
}

// Retarget near the end (OutQuint at step 27 where 1 - alpha <= 1e-4) stays continuous within 1e-6 and lands on target.
JAGE_TEST(channels, retarget_near_the_end_stays_continuous) {
    Fixture fx;
    const e::Entity a = fx.make({0, 0, 0});
    tw::Spec sp;
    sp.duration = 1.0;
    sp.ease = tw::Ease::OutQuint;
    const tw::Handle h = tw::move(fx.w, a, {10, 0, 0}, sp);
    fx.s.run(27);
    const s::Vec3 before = fx.t(a).position;
    JAGE_CHECK(tw::retarget(fx.w, h, s::Vec3{20, 0, 0}, false));
    const auto* pa = fx.w.get_read<tw::TweenPosition>(a);
    const s::Vec3 eval = tw::detail::vec_at(pa->clock, pa->from, pa->to, tw::detail::point_at(pa->clock, pa->clock.phase));
    JAGE_CHECK(near3(eval, before, 1e-6f));
    fx.s.run(1);
    JAGE_CHECK(fx.t(a).position.x > before.x && fx.t(a).position.x < 20.0f);
    fx.s.run(30);
    JAGE_CHECK(!tw::alive(fx.w, h) && same(fx.t(a).position, {20, 0, 0}));
}

// Retarget on multi-loop Restart/Incremental/Yoyo, field quaternion past pi, reversed track error, and ended/killed handles.
JAGE_TEST(channels, retarget_on_loops_ends_where_the_manual_says) {
    Fixture fx;
    // 1. Incremental, 2 loops, linear 0.5 s, 0 to 10: retarget at step 22 to 30 -> continuous and ends at cur + 2 * (30 - cur).
    const e::Entity inc = fx.make({0, 0, 0});
    tw::Spec si = linear(0.5);
    si.loops = 2;
    si.loop = tw::Loop::Incremental;
    const tw::Handle hi = tw::move(fx.w, inc, {10, 0, 0}, si);
    fx.s.run(22);
    const s::Vec3 cur_i = fx.t(inc).position;
    JAGE_CHECK(tw::retarget(fx.w, hi, s::Vec3{30, 0, 0}, false));
    const auto* pi = fx.w.get_read<tw::TweenPosition>(inc);
    const s::Vec3 eval_i = tw::detail::vec_at(pi->clock, pi->from, pi->to, tw::detail::point_at(pi->clock, pi->clock.phase));
    JAGE_CHECK(near3(eval_i, cur_i, 1e-6f));
    fx.s.run(30);
    const s::Vec3 exp_inc{cur_i.x + 2.0f * (30.0f - cur_i.x), cur_i.y + 2.0f * (0.0f - cur_i.y), cur_i.z + 2.0f * (0.0f - cur_i.z)};
    JAGE_CHECK(!tw::alive(fx.w, hi) && near3(fx.t(inc).position, exp_inc, 1e-4f));

    // 2. Yoyo, 2 loops, linear 0.5 s, 0 to 10: retarget at step 22 to 30 -> continuous and ends at cur.
    const e::Entity yo = fx.make({0, 0, 0});
    tw::Spec sy = linear(0.5);
    sy.loops = 2;
    sy.loop = tw::Loop::Yoyo;
    const tw::Handle hy = tw::move(fx.w, yo, {10, 0, 0}, sy);
    fx.s.run(22);
    const s::Vec3 cur_y = fx.t(yo).position;
    JAGE_CHECK(tw::retarget(fx.w, hy, s::Vec3{30, 0, 0}, false));
    const auto* py = fx.w.get_read<tw::TweenPosition>(yo);
    const s::Vec3 eval_y = tw::detail::vec_at(py->clock, py->from, py->to, tw::detail::point_at(py->clock, py->clock.phase));
    JAGE_CHECK(near3(eval_y, cur_y, 1e-6f));
    fx.s.run(30);
    JAGE_CHECK(!tw::alive(fx.w, hy) && near3(fx.t(yo).position, cur_y, 1e-4f));

    // 3. Field quaternion with 90 degrees remaining at alpha = 0.75 (total = 360 deg >= pi): continuous within 1e-6 rad.
    const e::Entity fq = fx.make();
    fx.w.get<TweenTestBody>(fq)->spin = s::Quat{0, 0, 0, 1};
    const s::Quat q90 = tw::detail::euler_quat(0, 90, 0);
    const tw::Handle hq = tw::field(fx.w, fq, tw::bind(&TweenTestBody::spin),
                                    tw::value(static_cast<double>(q90.x), static_cast<double>(q90.y), static_cast<double>(q90.z), static_cast<double>(q90.w)), linear(20.0 / 30.0));
    fx.s.run(15);  // alpha = 0.75, angle = 67.5 deg about Y
    const s::Quat cur_q = fx.w.get_read<TweenTestBody>(fq)->spin;
    const s::Quat target_q = tw::detail::euler_quat(0, 157.5, 0);  // 90 deg remaining
    JAGE_CHECK(tw::retarget(fx.w, hq, target_q, false));
    const auto* fl = fx.w.get_read<tw::TweenFields>(fq);
    const auto pf = tw::detail::point_at(fl->tracks[0].clock, fl->tracks[0].clock.phase);
    const s::Quat qf{static_cast<float>(fl->tracks[0].from[0]), static_cast<float>(fl->tracks[0].from[1]), static_cast<float>(fl->tracks[0].from[2]),
                     static_cast<float>(fl->tracks[0].from[3])};
    const s::Quat qt{static_cast<float>(fl->tracks[0].to[0]), static_cast<float>(fl->tracks[0].to[1]), static_cast<float>(fl->tracks[0].to[2]),
                     static_cast<float>(fl->tracks[0].to[3])};
    const s::Quat eval_q = tw::detail::slerp_quat(qf, qt, pf.eased);
    JAGE_CHECK(quat_angle(eval_q, cur_q) < 1e-6);
    fx.s.run(20);
    JAGE_CHECK(!tw::alive(fx.w, hq) && quat_angle(fx.w.get_read<TweenTestBody>(fq)->spin, target_q) < 1e-5);

    // 4. Reversed track retarget refused with one Error (with and without restart_clock).
    const e::Entity rev = fx.make({0, 0, 0});
    tw::Spec sr = linear(0.5);
    sr.time_scale = -1.0;
    const tw::Handle hr = tw::move(fx.w, rev, {10, 0, 0}, sr);
    fx.s.run(3);
    const std::uint64_t e0 = errors();
    JAGE_CHECK(!tw::retarget(fx.w, hr, s::Vec3{20, 0, 0}, false) && errors() == e0 + 1);
    JAGE_CHECK(!tw::retarget(fx.w, hr, s::Vec3{20, 0, 0}, true) && errors() == e0 + 2);

    // 5. Ended (completed) and killed handles answer false without Error and change nothing.
    const e::Entity done = fx.make({0, 0, 0});
    const tw::Handle hd = tw::move(fx.w, done, {5, 0, 0}, linear(0.1));
    fx.s.run(4);
    JAGE_CHECK(!tw::alive(fx.w, hd));
    const std::uint64_t e1 = errors();
    JAGE_CHECK(!tw::retarget(fx.w, hd, s::Vec3{99, 0, 0}, false) && errors() == e1 && same(fx.t(done).position, {5, 0, 0}));
    const tw::Handle hk = tw::move(fx.w, done, {15, 0, 0}, linear(0.5));
    JAGE_CHECK(tw::control(fx.w, hk, tw::Control::Kill));
    JAGE_CHECK(!tw::retarget(fx.w, hk, s::Vec3{99, 0, 0}, false) && errors() == e1 && same(fx.t(done).position, {5, 0, 0}));
}

// A world-space track whose entity is reparented mid-flight resolves against the new parent chain from the next step.
JAGE_TEST(channels, world_space_track_reparented_resolves_against_new_parent) {
    Fixture fx;
    const e::Entity p1 = fx.make({10, 0, 0});
    const e::Entity p2 = fx.make({-20, 5, 0});
    fx.w.get<Transform>(p2)->rotation = tw::detail::euler_quat(0, 90, 0);
    const e::Entity c = fx.make({0, 0, 0});
    JAGE_CHECK(e::set_parent(fx.w, c, p1));
    tw::Spec sw = linear(0.5);
    sw.space = tw::Space::World;
    const tw::Handle h = tw::move(fx.w, c, {30, 10, -4}, sw);
    fx.s.run(5);
    JAGE_CHECK(e::set_parent(fx.w, c, p2));
    fx.s.run(10);
    JAGE_CHECK(!tw::alive(fx.w, h));
    const auto pw2 = tw::detail::parent_world_of(fx.w, c);
    const s::Vec3 wpos = tw::detail::world_point(pw2, fx.t(c).position);
    JAGE_CHECK(near3(wpos, {30, 10, -4}, 1e-4f));
}

// Space::World on a field track is refused with one Error.
JAGE_TEST(channels, world_space_on_field_track_is_refused) {
    Fixture fx;
    const e::Entity x = fx.make();
    tw::Spec sw = linear(0.5);
    sw.space = tw::Space::World;
    const std::uint64_t e0 = errors();
    JAGE_CHECK(!tw::field(fx.w, x, tw::bind(&TweenTestBody::speed), tw::value(5), sw).valid() && errors() == e0 + 1);
}

// --- managed bridge, delays and world time scale ------------------------------------------------------------------------

namespace {
struct ManagedDispatchCapture {
    static inline std::uint32_t calls = 0;
    static inline std::uint32_t delay_completes = 0;
    static inline std::vector<JageTweenEvent> seen;
    static void reset() {
        calls = 0;
        delay_completes = 0;
        seen.clear();
    }
    static void record(JageWorld*, const JageTweenEvent* evs, std::uint32_t count) {
        ++calls;
        for (std::uint32_t i = 0; i < count; ++i) {
            seen.push_back(evs[i]);
            if (evs[i].lane == static_cast<std::uint8_t>(tw::Lane::Delay) && evs[i].kind == 2) ++delay_completes;
        }
    }
};
}  // namespace

// Managed dispatch reads the watched event list (no TweenEvents on the entity), tween_watch attaches late, and predict adds 0 callbacks.
JAGE_TEST(events, managed_dispatch_uses_watched_list_and_skips_resimulation) {
    ManagedDispatchCapture::reset();
    const JageApi& api = jage::scripting::api();
    api.tween_set_dispatch(&ManagedDispatchCapture::record);
    struct ResetDispatch {
        const JageApi& a;
        ~ResetDispatch() { a.tween_set_dispatch(nullptr); }
    } reset{api};

    Fixture fx;
    JageTweenQueue* q = api.tween_queue(reinterpret_cast<JageWorld*>(&fx.w));
    JAGE_CHECK(q != nullptr);
    if (q == nullptr) return;
    q->watched = 1;

    const e::Entity x = fx.make();
    tw::Spec sp = linear(0.1);  // 3 steps per loop at 30 Hz
    sp.loops = -1;
    // Start unwatched and without record_events, then attach watch via ABI tween_watch after start.
    const tw::Handle h = tw::move(fx.w, x, {10, 0, 0}, sp);
    JAGE_CHECK(h.valid() && !fx.w.has<tw::TweenEvents>(x));
    const JageTweenHandle ah{h.owner, h.serial, static_cast<std::uint8_t>(h.lane), h.world_epoch, h.world_slot};
    JAGE_CHECK(api.tween_watch(reinterpret_cast<JageWorld*>(&fx.w), &ah) != 0);
    JAGE_CHECK(!fx.w.has<tw::TweenEvents>(x));

    fx.s.run(2);
    JAGE_CHECK(ManagedDispatchCapture::seen.empty());
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(sim::capture(fx.s, nullptr, bytes, error));

    fx.s.run(2);
    JAGE_CHECK(ManagedDispatchCapture::calls == 1 && ManagedDispatchCapture::seen.size() == 1 &&
               ManagedDispatchCapture::seen[0].kind == 1 && ManagedDispatchCapture::seen[0].loop == 1 &&
               ManagedDispatchCapture::seen[0].serial == h.serial);
    ManagedDispatchCapture::reset();

    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (snap == nullptr) return;
    JAGE_CHECK(sim::restore(snap, fx.s, nullptr, error));
    fx.s.predict(3);
    fx.s.predict(4);
    JAGE_CHECK(ManagedDispatchCapture::calls == 0 && ManagedDispatchCapture::seen.empty());

    fx.s.run(1);
    JAGE_CHECK(ManagedDispatchCapture::calls == 0 && ManagedDispatchCapture::seen.empty());
    fx.s.run(1);
    JAGE_CHECK(ManagedDispatchCapture::calls == 1 && ManagedDispatchCapture::seen.size() == 1 &&
               ManagedDispatchCapture::seen[0].kind == 1 && ManagedDispatchCapture::seen[0].loop == 2);
}

// Native ABI control, state and watch refuse a handle issued by another world with one Error each.
JAGE_TEST(control, abi_refuses_foreign_world_handle) {
    const JageApi& api = jage::scripting::api();
    Fixture a, b;
    const e::Entity ea = a.make(), eb = b.make();
    const tw::Handle ha = tw::move(a.w, ea, {10, 0, 0}, linear(1.0));
    const tw::Handle hb = tw::move(b.w, eb, {10, 0, 0}, linear(1.0));
    JAGE_CHECK(ha.valid() && hb.valid());
    const JageTweenHandle aha{ha.owner, ha.serial, static_cast<std::uint8_t>(ha.lane), ha.world_epoch, ha.world_slot};
    auto* wb = reinterpret_cast<JageWorld*>(&b.w);
    const std::uint64_t e0 = errors();
    JAGE_CHECK(api.tween_control(wb, &aha, static_cast<std::uint8_t>(tw::Control::Kill), 0.0) == 0);
    JAGE_CHECK(errors() == e0 + 1);
    JAGE_CHECK(api.tween_state(wb, &aha, nullptr, nullptr, nullptr, nullptr, nullptr) == 0 && errors() == e0 + 2);
    JAGE_CHECK(api.tween_watch(wb, &aha) == 0 && errors() == e0 + 3);
    JAGE_CHECK(tw::alive(b.w, hb) && tw::alive(a.w, ha));
}

// Standalone tw::delay lives in world state: a snapshot mid-delay restored into a new world fires on the exact same step.
JAGE_TEST(control, delay_survives_snapshot_restore_and_fires_on_same_step) {
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint64_t> straight_hashes;
    std::uint64_t straight_fire_step = 0;
    {
        Fixture fx;
        tw::Spec sp;
        sp.watched = true;
        const tw::Handle h = tw::delay(fx.w, 10.0 / 30.0, sp);
        JAGE_CHECK(h.valid() && h.lane == tw::Lane::Delay && tw::alive(fx.w, h));
        fx.s.run(4);
        JAGE_CHECK(tw::alive(fx.w, h));
        std::string error;
        JAGE_CHECK(sim::capture(fx.s, nullptr, bytes, error));
        std::vector<tw::EventEntry> evs;
        for (std::uint64_t k = 5; k <= 12; ++k) {
            fx.s.run(1);
            straight_hashes.push_back(e::world_hash(fx.w));
            tw::take_events(fx.w, evs);
            for (const tw::EventEntry& ev : evs)
                if (ev.lane == tw::Lane::Delay && ev.kind == tw::TweenEventKind::Completed) straight_fire_step = k;
        }
        JAGE_CHECK(!tw::alive(fx.w, h) && straight_fire_step == 10);
    }
    std::string error;
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (snap == nullptr) return;
    e::World w;
    sim::Simulation s(w, 30);
    JAGE_CHECK(sim::restore(snap, s, nullptr, error));
    std::uint64_t restored_fire_step = 0;
    std::size_t hashes_ok = 0;
    std::vector<tw::EventEntry> evs;
    for (std::uint64_t k = 5; k <= 12; ++k) {
        s.run(1);
        if (e::world_hash(w) == straight_hashes[static_cast<std::size_t>(k - 5)]) ++hashes_ok;
        tw::take_events(w, evs);
        for (const tw::EventEntry& ev : evs)
            if (ev.lane == tw::Lane::Delay && ev.kind == tw::TweenEventKind::Completed) restored_fire_step = k;
    }
    JAGE_CHECK(restored_fire_step == straight_fire_step && hashes_ok == straight_hashes.size());
}

// World-wide time scale lives in TweenSettings: 0.5 survives snapshot restore and applies to starts made after restore.
JAGE_TEST(control, world_time_scale_survives_snapshot_restore_and_applies_to_later_starts) {
    std::vector<std::uint8_t> bytes;
    {
        Fixture fx;
        (void)fx.make();
        JAGE_CHECK(tw::set_world_time_scale(fx.w, 0.5));
        JAGE_CHECK(std::fabs(tw::world_time_scale(fx.w) - 0.5) <= 1e-6);
        fx.s.run(1);
        std::string error;
        JAGE_CHECK(sim::capture(fx.s, nullptr, bytes, error));
    }
    std::string error;
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (snap == nullptr) return;
    e::World w;
    sim::Simulation s(w, 30);
    JAGE_CHECK(sim::restore(snap, s, nullptr, error));
    JAGE_CHECK(std::fabs(tw::world_time_scale(w) - 0.5) <= 1e-6);
    const e::TypeId types[] = {e::type_id<Transform>()};
    const e::Entity x = w.create(types);
    w.set(x, Transform{});
    const tw::Handle h = tw::move(w, x, {12, 0, 0}, linear(6.0 / 30.0));  // 6 base steps -> 12 steps at rate 0.5
    JAGE_CHECK(h.valid());
    s.run(6);
    JAGE_CHECK(tw::alive(w, h) && std::fabs(w.get_read<Transform>(x)->position.x - 6.0f) <= 1e-4f);
    s.run(6);
    JAGE_CHECK(!tw::alive(w, h) && std::fabs(w.get_read<Transform>(x)->position.x - 12.0f) <= 1e-4f);
}

// Simulation::predict over k ticks after snapshot restore does not advance delays past restored step or refire callbacks.
JAGE_TEST(control, predict_does_not_advance_delay_early_or_refire_events) {
    ManagedDispatchCapture::reset();
    const JageApi& api = jage::scripting::api();
    api.tween_set_dispatch(&ManagedDispatchCapture::record);
    struct ResetDispatch {
        const JageApi& a;
        ~ResetDispatch() { a.tween_set_dispatch(nullptr); }
    } reset{api};

    Fixture fx;
    JageTweenQueue* q = api.tween_queue(reinterpret_cast<JageWorld*>(&fx.w));
    JAGE_CHECK(q != nullptr);
    if (q == nullptr) return;
    q->watched = 1;

    tw::Spec sp;
    sp.watched = true;
    const tw::Handle h1 = tw::delay(fx.w, 4.0 / 30.0, sp);  // completes at step 4
    const tw::Handle h2 = tw::delay(fx.w, 6.0 / 30.0, sp);  // completes at step 6
    JAGE_CHECK(h1.valid() && h2.valid());
    fx.s.run(2);
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(sim::capture(fx.s, nullptr, bytes, error));

    // Forward run through step 4 fires h1 once while h2 stays alive.
    fx.s.run(2);
    JAGE_CHECK(!tw::alive(fx.w, h1) && tw::alive(fx.w, h2) && ManagedDispatchCapture::delay_completes == 1);
    ManagedDispatchCapture::reset();

    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    if (snap == nullptr) return;
    // Restore to step 2 and predict ticks 3..4: 0 callback calls and 0 watched list entries during resimulation, and h2 stays alive.
    JAGE_CHECK(sim::restore(snap, fx.s, nullptr, error));
    JAGE_CHECK(tw::alive(fx.w, h1) && tw::alive(fx.w, h2));
    fx.s.predict(3);
    fx.s.predict(4);
    std::vector<tw::EventEntry> list;
    tw::take_events(fx.w, list);
    JAGE_CHECK(!tw::alive(fx.w, h1) && tw::alive(fx.w, h2) && ManagedDispatchCapture::delay_completes == 0 && list.empty());

    // Continuing forward from step 4: step 5 keeps h2 alive (0 callbacks), step 6 completes h2 (1 callback).
    fx.s.run(1);  // step 5
    JAGE_CHECK(tw::alive(fx.w, h2) && ManagedDispatchCapture::delay_completes == 0);
    fx.s.run(1);  // step 6
    JAGE_CHECK(!tw::alive(fx.w, h2) && ManagedDispatchCapture::delay_completes == 1);
}

// Destroyed world command-buffer handles refuse every tween command-buffer ABI entry with 0 and a scripting Error naming the entry.
JAGE_TEST(errors, destroyed_world_command_buffer_entries_refuse_without_dereference) {
    const JageApi& api = jage::scripting::api();
    JageWorld* dead_w = api.world_create();
    JageCommands* dead_cmd = api.world_commands(dead_w);
    JAGE_CHECK(dead_cmd != nullptr);
    api.world_destroy(dead_w);

    Fixture live;
    JageWorld* live_w = jage::scripting::handle(live.w);

    std::vector<std::string> errors;
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink(
        [](const jage::core::Diagnostic& d, void* u) {
            if (d.severity == jage::core::Severity::Error && d.subsystem == "scripting")
                static_cast<std::vector<std::string>*>(u)->emplace_back(d.message);
        },
        &errors);

    auto expect_refused = [&](std::string_view name, bool ok) {
        JAGE_CHECK(ok);
        JAGE_CHECK(!errors.empty() && errors.back().find(name) != std::string::npos);
    };

    JageTweenRecord rec{};
    JageTweenHandle out{};
    expect_refused("tween_start_commands", api.tween_start_commands(dead_cmd, live_w, &rec, &out) == 0);
    expect_refused("tween_control_commands", api.tween_control_commands(dead_cmd, &out, 0, 0.0) == 0);
    expect_refused("tween_control_all_commands", api.tween_control_all_commands(dead_cmd, 0, 0, 0, 0.0) == 0);

    jage::core::set_diagnostic_sink(before, before_user);
}
