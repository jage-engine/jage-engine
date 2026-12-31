#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/bench.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/sim/history.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace e = jage::ecs;
namespace sim = jage::sim;

struct SimTestCount {
    std::uint64_t hz1 = 0, hz10 = 0, hz20 = 0, hz50 = 0, hz100 = 0;
};
JAGE_COMPONENT(SimTestCount, 1) { JAGE_FIELD(hz1); JAGE_FIELD(hz10); JAGE_FIELD(hz20); JAGE_FIELD(hz50); JAGE_FIELD(hz100); }
struct SimTestSeed {
    std::uint32_t value = 0;
};
JAGE_COMPONENT(SimTestSeed, 1) { JAGE_FIELD(value); }
struct SimTestMarker {
    std::uint32_t value = 0;
};
JAGE_COMPONENT(SimTestMarker, 1) { JAGE_FIELD(value); }

namespace {

constexpr std::int64_t kEpoch = 1'792'368'000'000'000'000;  // 2026-10-19T00:00:00Z
constexpr std::int64_t kMs = 1'000'000;

// a main-thread system that records what it saw
struct Seen {
    std::uint64_t step, cycle;
    std::uint32_t period;
    double dt;
    std::int64_t dt_ns, utc_ns;
};
struct Recorder {
    std::string label;
    std::vector<Seen> seen;
    std::vector<std::string>* trace = nullptr;
    static void main(e::World&, const sim::Tick& t, void* user) {
        auto& r = *static_cast<Recorder*>(user);
        r.seen.push_back(Seen{t.step, t.cycle, t.period, t.dt, t.dt_ns, t.utc_ns});
        if (r.trace != nullptr) r.trace->push_back(r.label + "@" + std::to_string(t.step));
    }
};

sim::System main_system(std::string_view name, sim::Group g, std::uint32_t hz, std::uint32_t phase, std::int32_t order, Recorder& r) {
    return sim::System{name, "test", g, hz, phase, order, nullptr, {}, {}, nullptr, &Recorder::main, &r};
}

// the world hash after every step, from the last system of LateSimulation
struct HashLog {
    std::vector<std::uint64_t> hashes;
    static void main(e::World& w, const sim::Tick&, void* user) { static_cast<HashLog*>(user)->hashes.push_back(e::world_hash(w)); }
};

// the multirate scenario with a hash log
struct Run {
    e::World w;
    std::unique_ptr<sim::Simulation> sim;
    std::unique_ptr<sim::ScenarioData> data;
    HashLog log;
    Run(std::string_view scenario, std::uint32_t hz, std::size_t entities, std::uint64_t seed = 11) {
        sim = std::make_unique<sim::Simulation>(w, hz, kEpoch);
        std::string error;
        data = sim::create_scenario(scenario, *sim, w, seed, entities, error);
        if (data == nullptr) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(data != nullptr);
        log.hashes.push_back(e::world_hash(w));
        JAGE_CHECK(sim->add(sim::System{"hash-log", "test", sim::Group::LateSimulation, 0, 0, std::numeric_limits<std::int32_t>::max(), nullptr, {}, {}, nullptr, &HashLog::main, &log}) != sim::kNoSystem);
    }
};

class Pool {
public:
    explicit Pool(unsigned workers) : was_(jage::jobs::started()), previous_(jage::jobs::worker_count()) {
        if (was_) jage::jobs::stop();
        jage::jobs::start(workers);
    }
    ~Pool() {
        jage::jobs::stop();
        if (was_) jage::jobs::start(previous_);
    }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;
private:
    bool was_;
    unsigned previous_;
};

// floor(k * 10^9 / hz) == v, checked with 128-bit products: v * hz <= k * 10^9 < (v + 1) * hz
bool exact_floor(std::uint64_t k, std::uint32_t hz, std::int64_t v) {
    const auto lhs = jage::core::mul128(static_cast<std::uint64_t>(v), hz);
    const auto mid = jage::core::mul128(k, 1'000'000'000ULL);
    const auto rhs = jage::core::mul128(static_cast<std::uint64_t>(v) + 1, hz);
    const auto le = [](jage::core::Mul128 a, jage::core::Mul128 b) { return a.hi < b.hi || (a.hi == b.hi && a.lo <= b.lo); };
    const auto lt = [](jage::core::Mul128 a, jage::core::Mul128 b) { return a.hi < b.hi || (a.hi == b.hi && a.lo < b.lo); };
    return le(lhs, mid) && lt(mid, rhs);
}

std::size_t first_difference(const std::vector<std::uint64_t>& a, const std::vector<std::uint64_t>& b) {
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) if (a[i] != b[i]) return i;
    return a.size() == b.size() ? std::numeric_limits<std::size_t>::max() : n;
}

bool same(const std::vector<std::uint64_t>& a, const std::vector<std::uint64_t>& b, std::string_view label) {
    const std::size_t d = first_difference(a, b);
    if (d == std::numeric_limits<std::size_t>::max()) return true;
    std::printf("    %.*s: hash sequences differ first at step %zu (sizes %zu and %zu)\n", static_cast<int>(label.size()), label.data(), d, a.size(), b.size());
    return false;
}

}  // namespace

JAGE_TEST(clock, arithmetic) {
    const sim::Clock c100{100, kEpoch, 0};
    JAGE_CHECK(c100.elapsed_ns(0) == 0 && c100.elapsed_ns(1) == 10 * kMs && c100.elapsed_ns(1'000'000) == 10'000'000'000'000);
    JAGE_CHECK(c100.utc_ns(10'000'000) == kEpoch + 100'000'000'000'000);
    const sim::Clock c30{30, 0, 0};
    JAGE_CHECK(c30.elapsed_ns(1) == 33'333'333 && c30.elapsed_ns(2) == 66'666'666 && c30.elapsed_ns(3) == 100'000'000 && c30.elapsed_ns(30) == 1'000'000'000);
    JAGE_CHECK(c30.elapsed_ns(10'000'000) == 333'333'333'333'333);
    const sim::Clock c60{60, 0, 0};
    JAGE_CHECK(c60.elapsed_ns(10'000'000) == 166'666'666'666'666);
    // every rate and many step counts: the exact floor, monotonic, no drift
    for (const std::uint32_t hz : {1u, 7u, 10u, 30u, 60u, 100u, 144u, 1000u, 999'983u, 1'000'000u}) {
        const sim::Clock c{hz, 0, 0};
        std::int64_t last = -1;
        for (std::uint64_t k : {0ULL, 1ULL, 2ULL, 3ULL, 59ULL, 60ULL, 61ULL, 1'000'003ULL, 123'456'789ULL, 10'000'000'000ULL, 9'000'000'000'000ULL}) {
            if (k / hz > 9'000'000'000ULL) continue;  // past the int64 range of simulated nanoseconds (2262)
            const std::int64_t v = c.elapsed_ns(k);
            JAGE_CHECK(exact_floor(k, hz, v));
            JAGE_CHECK(v >= last);
            last = v;
        }
    }
    // run-until-UTC and the real-time target: the first step ending at or after, the last step ending at or before
    jage::core::Rng r = jage::core::Rng::stream(1, "sim.test.clock");
    for (int i = 0; i < 20000; ++i) {
        const std::uint32_t hz = static_cast<std::uint32_t>(r.range(1, 1'000'000));
        const sim::Clock c{hz, kEpoch, 0};
        const std::int64_t d = r.range(0, 4'000'000'000'000'000);
        const std::uint64_t k = c.step_at_or_after(kEpoch + d);
        JAGE_CHECK(c.elapsed_ns(k) >= d && (k == 0 || c.elapsed_ns(k - 1) < d));
        const std::uint64_t w = c.steps_within(d);
        JAGE_CHECK(c.elapsed_ns(w) <= d && c.elapsed_ns(w + 1) > d);
    }
    JAGE_CHECK(c100.step_at_or_after(kEpoch - 5) == 0 && c100.steps_within(-1) == 0 && c100.steps_within(0) == 0);
    // float accumulation drifts, the integer clock does not (manual chapter 17 "Time representation")
    double accumulated = 0;
    for (int i = 0; i < 10'000'000; ++i) accumulated += 1.0 / 30.0;
    const double exact = 10'000'000.0 / 30.0;
    std::printf("    10^7 steps at 30 Hz: accumulated double %.9f s, exact %.9f s, drift %.3f us; the clock: %lld ns\n", accumulated, exact,
                (accumulated - exact) * 1e6, static_cast<long long>(c30.elapsed_ns(10'000'000)));
    JAGE_CHECK(accumulated != exact);
}

JAGE_TEST(text, utc) {
    std::int64_t t = 0;
    JAGE_CHECK(sim::format_utc(0) == "1970-01-01T00:00:00Z");
    JAGE_CHECK(sim::parse_utc("2000-01-01T00:00:00Z", t) && t == 946'684'800'000'000'000);
    JAGE_CHECK(sim::parse_utc("2026-10-19T00:00:00Z", t) && t == kEpoch);
    JAGE_CHECK(sim::parse_utc("2026-10-19 12:34:56.789Z", t) && sim::format_utc(t) == "2026-10-19T12:34:56.789000000Z");
    JAGE_CHECK(sim::parse_utc("2024-02-29T23:59:59.000000001Z", t) && sim::format_utc(t) == "2024-02-29T23:59:59.000000001Z");
    JAGE_CHECK(!sim::parse_utc("2026-02-29T00:00:00Z", t));   // not a leap year
    JAGE_CHECK(!sim::parse_utc("2016-12-31T23:59:60Z", t));   // a leap second has no POSIX instant
    JAGE_CHECK(!sim::parse_utc("2026-13-01T00:00:00Z", t) && !sim::parse_utc("2026-10-19T24:00:00Z", t) && !sim::parse_utc("2026-10-19T00:00:00", t));
    JAGE_CHECK(!sim::parse_utc("2026-10-19T00:00:00.Z", t) && !sim::parse_utc("2026-10-19T00:00:00.1234567890Z", t) && !sim::parse_utc("", t));
    JAGE_CHECK(sim::parse_utc("1969-12-31T23:59:59.5Z", t) && t == -500'000'000 && sim::format_utc(t) == "1969-12-31T23:59:59.500000000Z");
    // the ends of int64 nanoseconds
    JAGE_CHECK(sim::parse_utc("2262-04-11T23:47:16.854775807Z", t) && t == std::numeric_limits<std::int64_t>::max());
    JAGE_CHECK(!sim::parse_utc("2262-04-11T23:47:16.854775808Z", t));
    JAGE_CHECK(sim::parse_utc("1677-09-21T00:12:43.145224192Z", t) && t == std::numeric_limits<std::int64_t>::min());
    JAGE_CHECK(!sim::parse_utc("1677-09-21T00:12:43.145224191Z", t));
    JAGE_CHECK(sim::format_utc(std::numeric_limits<std::int64_t>::min()) == "1677-09-21T00:12:43.145224192Z");
    JAGE_CHECK(sim::format_utc(std::numeric_limits<std::int64_t>::max()) == "2262-04-11T23:47:16.854775807Z");
    // round trip of many instants
    jage::core::Rng r = jage::core::Rng::stream(2, "sim.test.text");
    for (int i = 0; i < 20000; ++i) {
        const auto v = static_cast<std::int64_t>(r.next_u64());
        std::int64_t back = 0;
        JAGE_CHECK(sim::parse_utc(sim::format_utc(v), back) && back == v);
    }
}

JAGE_TEST(text, scale) {
    std::uint32_t n = 0, d = 0;
    JAGE_CHECK(sim::parse_scale("10", n, d) && n == 10 && d == 1);
    JAGE_CHECK(sim::parse_scale("0.25", n, d) && n == 1 && d == 4);
    JAGE_CHECK(sim::parse_scale("1/4", n, d) && n == 1 && d == 4);
    JAGE_CHECK(sim::parse_scale("2.5", n, d) && n == 5 && d == 2);
    JAGE_CHECK(sim::parse_scale("6/4", n, d) && n == 3 && d == 2);
    JAGE_CHECK(sim::parse_scale("0.000001", n, d) && n == 1 && d == 1'000'000);
    for (const char* bad : {"2.5/1", "0.0000001", "1000001", "0", "0/5", "5/0", "", "x", "1e-07", "-1", "1.", ".", "1/2/3"})
        JAGE_CHECK(!sim::parse_scale(bad, n, d));
}

// Bug: a history record copied the disabled rows of a query that excludes them, so lag compensation could hit a disabled entity.
JAGE_TEST(state, a_history_record_skips_the_disabled_rows_of_a_query) {
    e::World w;
    const e::Entity a = w.create<SimTestSeed>(), b = w.create<SimTestSeed>(), c = w.create<SimTestSeed>();
    w.get<SimTestSeed>(b)->value = 2;
    w.set_enabled(b, false);
    const e::TypeId seed = e::type_id<SimTestSeed>();
    sim::HistoryRing ring(4);
    JAGE_CHECK(ring.track(seed));
    e::Query matching(w, e::QueryDesc{{seed}, {}, {}, {}, false});
    e::Query every(w, e::QueryDesc{{seed}, {}, {}, {}, true});
    ring.begin(1);
    ring.record(matching);
    ring.begin(2);
    ring.record(every);
    JAGE_CHECK(ring.entities(1).size() == 2 && ring.find(1, a, seed) != nullptr && ring.find(1, c, seed) != nullptr && ring.find(1, b, seed) == nullptr);
    JAGE_CHECK(ring.entities(2).size() == 3 && ring.find(2, b, seed) != nullptr);
    w.set_enabled(b, true);
    ring.begin(3);
    ring.record(matching);
    JAGE_CHECK(ring.entities(3).size() == 3 && ring.find(3, b, seed) != nullptr);
}

JAGE_TEST(state, encode_restore) {
    sim::TimeState s;
    s.base_hz = 100;
    s.epoch_ns = kEpoch;
    s.step = 123'456'789'012;
    s.pace = sim::Pace::Unbounded;
    s.paused = true;
    s.scale_num = 3;
    s.scale_den = 7;
    s.stop_at = 123'456'790'000;
    const std::vector<std::uint8_t> bytes = sim::encode_time_state(s);
    JAGE_CHECK(bytes.size() == sim::kTimeStateBytes && std::memcmp(bytes.data(), "SFTS", 4) == 0);
    sim::TimeState back;
    std::string error;
    JAGE_CHECK(sim::decode_time_state(bytes, back, error) && back == s);
    std::vector<std::uint8_t> bad = bytes;
    bad[0] = 'X';
    JAGE_CHECK(!sim::decode_time_state(bad, back, error) && error.find("magic") != std::string::npos);
    bad = bytes;
    bad[4] = 2;
    JAGE_CHECK(!sim::decode_time_state(bad, back, error) && error.find("version") != std::string::npos);
    JAGE_CHECK(!sim::decode_time_state(std::span<const std::uint8_t>(bytes.data(), 40), back, error));
    bad = bytes;
    bad[8] = bad[9] = bad[10] = bad[11] = 0;
    JAGE_CHECK(!sim::decode_time_state(bad, back, error));

    // a run of 100 steps equals 37 steps, a saved and restored state in another Simulation, and 63 more
    Recorder whole, first, second;
    {
        e::World w;
        sim::Simulation a(w, 100, kEpoch);
        (void)a.add(main_system("ten", sim::Group::Simulation, 10, 3, 0, whole));
        JAGE_CHECK(a.run(100) == 100);
    }
    std::vector<std::uint8_t> saved;
    {
        e::World w;
        sim::Simulation a(w, 100, kEpoch);
        (void)a.add(main_system("ten", sim::Group::Simulation, 10, 3, 0, first));
        a.set_scale(5, 2);
        a.stop_at(80);
        JAGE_CHECK(a.run(37) == 37);
        saved = sim::encode_time_state(a.state());
    }
    {
        e::World w;
        sim::Simulation b(w, 100, 0);
        (void)b.add(main_system("ten", sim::Group::Simulation, 10, 3, 0, second));
        sim::TimeState st;
        JAGE_CHECK(sim::decode_time_state(saved, st, error) && b.restore(st, error));
        JAGE_CHECK(b.step() == 37 && b.now_ns() == kEpoch + 370 * kMs && b.scale_num() == 5 && b.scale_den() == 2 && b.stop_step() == 80);
        JAGE_CHECK(b.run(63) == 43 && b.paused() && b.step() == 80);  // the restored stop point holds
        JAGE_CHECK(b.run(20) == 20 && b.step() == 100);
        sim::TimeState other = b.state();
        other.base_hz = 50;
        JAGE_CHECK(!b.restore(other, error) && error.find("base rate") != std::string::npos);
    }
    first.seen.insert(first.seen.end(), second.seen.begin(), second.seen.end());
    JAGE_CHECK(first.seen.size() == whole.seen.size() && whole.seen.size() == 10);
    for (std::size_t i = 0; i < whole.seen.size() && i < first.seen.size(); ++i)
        JAGE_CHECK(first.seen[i].step == whole.seen[i].step && first.seen[i].cycle == whole.seen[i].cycle && first.seen[i].utc_ns == whole.seen[i].utc_ns);
}

// Acceptance: 1 to 100 Hz systems run exactly their counts over 10^6 base steps.
namespace {
// checks every run of a system as it happens (10^6 records would be 48 MB)
struct RateCheck {
    std::uint32_t period = 1;
    std::uint64_t runs = 0;
    bool ok = true;
    static void main(e::World&, const sim::Tick& t, void* user) {
        auto& c = *static_cast<RateCheck*>(user);
        const std::uint64_t i = c.runs++;
        c.ok = c.ok && t.cycle == i && t.period == c.period && t.step == (i + 1) * c.period && (t.step - 1) % c.period == c.period - 1;
        c.ok = c.ok && t.utc_ns == kEpoch + static_cast<std::int64_t>(t.step - 1) * 10 * kMs && t.dt_ns == static_cast<std::int64_t>(c.period) * 10 * kMs;
        c.ok = c.ok && t.dt == static_cast<double>(c.period) / 100.0;
    }
};
}  // namespace

JAGE_TEST(rates, million_steps) {
    e::World w;
    sim::Simulation s(w, 100, kEpoch);
    RateCheck checks[5];
    const std::uint32_t rates[] = {1, 10, 20, 50, 100};
    for (int i = 0; i < 5; ++i) {
        checks[i].period = 100 / rates[i];
        JAGE_CHECK(s.add(sim::System{"rate", "test", sim::Group::Simulation, rates[i], checks[i].period - 1, 0, nullptr, {}, {}, nullptr, &RateCheck::main, &checks[i]}) != sim::kNoSystem);
    }
    const std::int64_t t0 = jage::platform::monotonic_ns();
    JAGE_CHECK(s.run(1'000'000) == 1'000'000);
    const double seconds = static_cast<double>(jage::platform::monotonic_ns() - t0) / 1e9;
    std::printf("    10^6 base steps with main-thread systems at 1, 10, 20, 50 and 100 Hz: %.3f s\n", seconds);
    JAGE_CHECK(s.step() == 1'000'000 && s.now_ns() == kEpoch + 1'000'000LL * 10 * kMs);
    for (const RateCheck& c : checks) JAGE_CHECK(c.ok && c.runs == 1'000'000 / c.period);
    for (const sim::SystemInfo& i : s.systems()) JAGE_CHECK(i.runs == 1'000'000 / i.period);
}

namespace {
template <std::uint64_t SimTestCount::*Field>
void count_chunk(e::World&, e::ChunkView& v, const sim::Tick&, void*) {
    for (SimTestCount& c : v.get<SimTestCount>()) ++(c.*Field);
}
}  // namespace

JAGE_TEST(rates, a_shared_simulation_rate_selects_only_due_chunks_and_keeps_sleeping_rows_unchanged) {
    constexpr auto rate = e::type_id<sim::SimulationLod>();
    e::World w;
    sim::Simulation session(w, 30, kEpoch);
    const auto slow = w.create<SimTestCount>();
    const auto asleep = w.create<SimTestCount>();
    const auto ungrouped = w.create<SimTestCount>();
    w.set_shared(slow, sim::SimulationLod{3, 1}.shared());
    w.set_shared(asleep, sim::SimulationLod{0, 0}.shared());
    w.get<SimTestCount>(asleep)->hz1 = 0x123456789abcdef0ull;
    e::QueryDesc desc;
    desc.all = {e::type_id<SimTestCount>()};
    desc.shared_types = {rate};
    e::Query q(w, desc);
    sim::System sys;
    sys.name = "test.lod";
    sys.query = &q;
    sys.writes = desc.all;
    sys.each = [](e::World&, e::ChunkView& v, const sim::Tick& t, void*) {
        for (auto& row : v.get<SimTestCount>()) {
            ++row.hz10;
            row.hz20 += t.step;
            row.hz50 += static_cast<std::uint64_t>(t.dt_ns);
            row.hz100 = t.cycle;
        }
    };
    std::string error;
    sys.hz = 10;
    JAGE_CHECK(session.add(sys, &error) == sim::kNoSystem && error.find("SimulationLod") != std::string::npos);
    sys.hz = 0;
    JAGE_CHECK(session.add(sys) != sim::kNoSystem);
    JAGE_CHECK(session.run(6) == 6);
    const auto systems = session.systems();
    JAGE_CHECK(systems.size() == 1 && systems[0].simulation_lod && systems[0].selected_rows == 0 && systems[0].skipped_rows == 2);
    const auto& done = *w.get_read<SimTestCount>(slow);
    JAGE_CHECK(done.hz10 == 2 && done.hz20 == 7 && done.hz50 == 200'000'000 && done.hz100 == 1);
    JAGE_CHECK(w.get_read<SimTestCount>(ungrouped)->hz10 == 0);
    JAGE_CHECK(w.get_read<SimTestCount>(asleep)->hz10 == 0);
    w.set_shared(asleep, sim::SimulationLod{1, 0}.shared());
    const auto& awake = *w.get_read<SimTestCount>(asleep);
    JAGE_CHECK(awake.hz1 == 0x123456789abcdef0ull && awake.hz10 == 0 && awake.hz20 == 0 && awake.hz50 == 0 && awake.hz100 == 0);
    JAGE_CHECK(session.run(3) == 3);
    const auto& moved = *w.get_read<SimTestCount>(asleep);
    JAGE_CHECK(moved.hz10 == 3 && moved.hz20 == 24 && moved.hz50 == 100'000'000 && moved.hz100 == 8);
}

JAGE_TEST(rates, patrol_intervals_are_data_and_reject_invalid_groups) {
    namespace j = jage::core::json;
    e::World w;
    sim::Simulation s(w, 30, kEpoch);
    std::string error;
    const auto with = [&](j::Array periods) {
        error.clear();
        return sim::create_scenario("simulation-lod", s, w, 5, 12, error, j::Object{{"periods", j::Value(std::move(periods))}});
    };
    JAGE_CHECK(!with({}) && !error.empty());
    JAGE_CHECK(!with({1, -1}) && !error.empty());
    JAGE_CHECK(!with({121}) && !error.empty());
    JAGE_CHECK(!with({1.5}) && !error.empty());
    JAGE_CHECK(s.systems().empty());
    auto data = with({0, 2});
    JAGE_CHECK(data != nullptr && s.run(4) == 4);
    if (!data) return;
    j::Object result;
    data->outcome(result);
    const j::Value doc(std::move(result));
    JAGE_CHECK(doc.find("updates") != nullptr && doc.find("updates")->as_int() == 12);
    JAGE_CHECK(doc.find("sleeping") != nullptr && doc.find("sleeping")->as_int() == 6);
}

// The same with chunk systems on the job system: every entity's counters equal the runs.
JAGE_TEST(rates, chunk_systems) {
    const Pool pool(4);
    e::World w;
    for (int i = 0; i < 64; ++i) (void)w.create<SimTestCount>();
    e::Query q(w, e::QueryDesc{{e::type_id<SimTestCount>()}, {}, {}, {}, false});
    sim::Simulation s(w, 100, kEpoch);
    const std::vector<e::TypeId> writes{e::type_id<SimTestCount>()};
    JAGE_CHECK(s.add(sim::System{"c1", "test", sim::Group::Simulation, 1, 17, 0, &q, writes, {}, &count_chunk<&SimTestCount::hz1>, nullptr, nullptr}) != sim::kNoSystem);
    JAGE_CHECK(s.add(sim::System{"c10", "test", sim::Group::Simulation, 10, 3, 0, &q, writes, {}, &count_chunk<&SimTestCount::hz10>, nullptr, nullptr}) != sim::kNoSystem);
    JAGE_CHECK(s.add(sim::System{"c20", "test", sim::Group::LateSimulation, 20, 0, 0, &q, writes, {}, &count_chunk<&SimTestCount::hz20>, nullptr, nullptr}) != sim::kNoSystem);
    JAGE_CHECK(s.add(sim::System{"c50", "test", sim::Group::Simulation, 50, 1, 0, &q, writes, {}, &count_chunk<&SimTestCount::hz50>, nullptr, nullptr}) != sim::kNoSystem);
    JAGE_CHECK(s.add(sim::System{"c100", "test", sim::Group::LateSimulation, 100, 0, 0, &q, writes, {}, &count_chunk<&SimTestCount::hz100>, nullptr, nullptr}) != sim::kNoSystem);
    JAGE_CHECK(s.run(20'000) == 20'000);
    bool ok = true;
    q.each_chunk([&](e::ChunkView& v) {
        for (const SimTestCount& c : v.get_read<SimTestCount>()) ok = ok && c.hz1 == 200 && c.hz10 == 2000 && c.hz20 == 4000 && c.hz50 == 10000 && c.hz100 == 20000;
    });
    JAGE_CHECK(ok);
}

namespace {
struct SpawnState {
    std::vector<std::string>* trace;
};
void spawn_markers(e::World& w, e::ChunkView& v, const sim::Tick& t, void*) {
    e::CommandBuffer& cb = w.commands();
    for (std::uint32_t i = 0; i < v.count; ++i) cb.set(cb.create<SimTestMarker>(), SimTestMarker{static_cast<std::uint32_t>(t.step)});
}
struct Observer {
    e::Query* markers = nullptr;
    std::vector<std::size_t> counts;
    static void main(e::World&, const sim::Tick&, void* user) {
        auto& o = *static_cast<Observer*>(user);
        o.counts.push_back(o.markers->entity_count());
    }
};
}  // namespace

// Order inside a step: group, then order, then registration; the rate never changes it.
JAGE_TEST(order, a_system_finds_the_work_its_declarations_order_before_it_done_at_entry) {
    int found = 0;
    for (const jage::core::Probe& p : jage::core::probes()) {
        if (p.subsystem != "sim" || p.name != "dependency-at-entry") continue;
        ++found;
        JAGE_CHECK(p.fn());
    }
    JAGE_CHECK(found == 1);
}

JAGE_TEST(order, groups_orders_rates) {
    e::World w;
    sim::Simulation s(w, 100, kEpoch);
    std::vector<std::string> trace;
    Recorder a, b, c, d, m;
    a.label = "A"; b.label = "B"; c.label = "C"; d.label = "D"; m.label = "M";
    for (Recorder* r : {&a, &b, &c, &d, &m}) r->trace = &trace;
    (void)s.add(main_system("D", sim::Group::LateSimulation, 20, 0, -100, d));  // late: after every Simulation system despite its order
    (void)s.add(main_system("A", sim::Group::Simulation, 100, 0, 5, a));
    (void)s.add(main_system("B", sim::Group::Simulation, 10, 0, -1, b));
    (void)s.add(main_system("C", sim::Group::Simulation, 50, 0, 5, c));         // same order as A, registered later
    (void)s.add(main_system("M", sim::Group::Simulation, 1, 0, 0, m));
    JAGE_CHECK(s.run(3) == 3);
    const std::vector<std::string> expected{"B@1", "M@1", "A@1", "C@1", "D@1", "A@2", "A@3", "C@3"};
    JAGE_CHECK(trace == expected);
    if (trace != expected) for (const std::string& x : trace) std::printf("    %s\n", x.c_str());

    // a chunk system's creates are visible to the main-thread system after it in the same group
    e::World w2;
    for (int i = 0; i < 3; ++i) (void)w2.create<SimTestSeed>();
    e::Query seeds(w2, e::QueryDesc{{e::type_id<SimTestSeed>()}, {}, {}, {}, false});
    e::Query markers(w2, e::QueryDesc{{e::type_id<SimTestMarker>()}, {}, {}, {}, false});
    sim::Simulation s2(w2, 10, 0);
    Observer o;
    o.markers = &markers;
    JAGE_CHECK(s2.add(sim::System{"observe", "test", sim::Group::Simulation, 0, 0, 1, nullptr, {}, {}, nullptr, &Observer::main, &o}) != sim::kNoSystem);
    JAGE_CHECK(s2.add(sim::System{"spawn", "test", sim::Group::Simulation, 5, 0, 0, &seeds, {}, {}, &spawn_markers, nullptr, nullptr}) != sim::kNoSystem);
    JAGE_CHECK(s2.run(4) == 4);
    const std::vector<std::size_t> counts{3, 3, 6, 6};  // spawn at steps 1 and 3 (5 Hz on 10 Hz), seen at once
    JAGE_CHECK(o.counts == counts);
}

namespace {
struct Presenter {
    std::vector<double> alphas, elapsed;
    std::vector<std::uint64_t> steps;
    static void main(e::World&, const sim::Tick& t, void* user) {
        auto& p = *static_cast<Presenter*>(user);
        p.alphas.push_back(t.alpha);
        p.steps.push_back(t.step);
        p.elapsed.push_back(t.elapsed);
    }
};
void present_each(e::World&, e::ChunkView& v, const sim::Tick&, void* user) {
    double sum = 0;
    for (const SimTestCount& c : v.get_read<SimTestCount>()) sum += static_cast<double>(c.hz100);
    *static_cast<double*>(user) += sum;
}
void present_records(e::World& w, e::ChunkView& v, const sim::Tick&, void*) {
    for (const e::Entity x : v.entities()) w.commands().destroy(x);
}
}  // namespace

namespace {
struct Sleeper {
    static void main(e::World&, const sim::Tick&, void*) { jage::platform::sleep_ns(2 * kMs); }
};
}  // namespace

JAGE_TEST(control, an_empty_presentation_keeps_its_share_out_of_the_saved_clock) {
    e::World world;
    sim::Simulation clock(world, 30);
    JAGE_CHECK(clock.run(2) == 2);
    const auto state = clock.state();
    const auto hash = e::world_hash(world);
    for (double share : {1.0, 0.75}) {
        clock.present(0, share);
        JAGE_CHECK(clock.stats().presentation_alpha == share && clock.alpha() == 0);
        JAGE_CHECK(sim::encode_time_state(clock.state()) == sim::encode_time_state(state) && e::world_hash(world) == hash);
    }
    std::string error;
    JAGE_CHECK(clock.restore(state, error) && clock.stats().presentation_alpha == 1);
    clock.present(0, 0.25);
    JAGE_CHECK(clock.step_once() == 1 && clock.stats().presentation_alpha == 1);
}

JAGE_TEST(control, pause_scale_stop_guard) {
    e::World w;
    sim::Simulation s(w, 100, kEpoch);
    // real time at 1x: 10 ms frames run one step each
    for (int i = 0; i < 5; ++i) JAGE_CHECK(s.frame(10 * kMs).steps == 1);
    JAGE_CHECK(s.step() == 5 && s.alpha() == 0);
    // half a step: alpha
    sim::FrameResult f = s.frame(5 * kMs);
    JAGE_CHECK(f.steps == 0 && f.alpha == 0.5);
    // pause: frames run nothing and keep alpha; a single step runs one
    s.pause(true);
    f = s.frame(30 * kMs);
    JAGE_CHECK(f.steps == 0 && s.step() == 5 && f.alpha == 0.5);
    JAGE_CHECK(s.step_once() == 1 && s.step() == 6 && s.paused() && s.alpha() == 0);
    s.pause(false);
    // scale 10: one 10 ms frame runs ten steps; 1/4: four frames run one
    JAGE_CHECK(s.set_scale(10) && s.frame(10 * kMs).steps == 10 && s.step() == 16);
    JAGE_CHECK(s.set_scale(1, 4));
    std::uint32_t steps = 0;
    for (int i = 0; i < 4; ++i) steps += s.frame(10 * kMs).steps;
    JAGE_CHECK(steps == 1 && s.step() == 17);
    JAGE_CHECK(s.frame(10 * kMs).alpha == 0.25);
    JAGE_CHECK(!s.set_scale(0) && !s.set_scale(1, 0) && !s.set_scale(sim::kMaxScale + 1));
    JAGE_CHECK(s.set_scale(1));
    // stop point through frames: stops exactly there and pauses
    s.stop_at(40);
    std::uint64_t frames = 0;
    bool stopped = false;
    while (!s.paused() && frames < 1000) { stopped = s.frame(16'666'667).stopped; ++frames; }
    JAGE_CHECK(stopped && s.paused() && s.step() == 40 && s.stop_step() == 0);
    // run until a UTC time: the first step ending at or after it
    s.pause(false);
    JAGE_CHECK(s.run_until_utc(kEpoch + 1'234 * kMs) == 84 && s.step() == 124 && s.now_ns() >= kEpoch + 1'234 * kMs && s.clock().utc_ns(123) < kEpoch + 1'234 * kMs);
    JAGE_CHECK(s.run_until(100) == 0 && s.run_until(130) == 6);
    // hitch: a 10 s frame is clamped to 250 ms
    f = s.frame(10'000 * kMs);
    JAGE_CHECK(f.steps == 25 && f.behind && s.stats().clamped_frames == 1);
    // spiral guard: at most 3 steps per frame, the backlog is dropped, the next frame is normal
    s.pacing.max_steps_per_frame = 3;
    f = s.frame(100 * kMs);
    JAGE_CHECK(f.steps == 3 && f.behind && s.stats().dropped_steps == 7 && s.alpha() == 0);
    f = s.frame(10 * kMs);
    JAGE_CHECK(f.steps == 1 && !f.behind);
    s.pacing.max_steps_per_frame = 0;
    // the wall-time budget: 2 ms steps against a 5 ms budget stop early, at least one step runs
    JAGE_CHECK(s.add(sim::System{"sleep", "test", sim::Group::Simulation, 0, 0, 0, nullptr, {}, {}, nullptr, &Sleeper::main, nullptr}) != sim::kNoSystem);
    s.pacing.step_budget_ns = 5 * kMs;
    f = s.frame(100 * kMs);
    JAGE_CHECK(f.steps >= 1 && f.steps < 10 && f.behind);
    // unbounded: frames run for the budget, alpha stays 0; zero budget: one step per frame
    s.set_pace(sim::Pace::Unbounded);
    s.pacing.step_budget_ns = 0;
    const std::uint64_t before = s.step();
    f = s.frame(0);
    JAGE_CHECK(f.steps == 1 && s.step() == before + 1 && f.alpha == 0);
}

// Stop points at or before the epoch stop now; host records stay pending while paused.
JAGE_TEST(control, epoch_stop_paused_clamp_host_records) {
    const Pool pool(2);
    e::World w;
    sim::Simulation s(w, 100, kEpoch);
    s.stop_at_utc(kEpoch);
    JAGE_CHECK(s.paused() && s.stop_step() == 0 && s.frame(10 * kMs).steps == 0 && s.step() == 0);
    s.pause(false);
    s.stop_at_utc(kEpoch - kMs);
    JAGE_CHECK(s.paused());
    s.stop_at_utc(kEpoch + 25 * kMs);
    JAGE_CHECK(s.stop_step() == 3);
    s.stop_at(0);
    // paused: a 10 s frame clamps without counting a hitch
    sim::FrameResult f = s.frame(10'000 * kMs);
    JAGE_CHECK(!f.behind && s.stats().clamped_frames == 0 && f.steps == 0);
    Presenter p;
    JAGE_CHECK(s.add(sim::System{"present", "test", sim::Group::Presentation, 0, 0, 0, nullptr, {}, {}, nullptr, &Presenter::main, &p}) != sim::kNoSystem);
    // a host record while paused
    const e::Entity placeholder = w.commands().create<SimTestMarker>();
    w.commands().set(placeholder, SimTestMarker{7});
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    for (int i = 0; i < 3; ++i) (void)s.frame(16 * kMs);
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors && p.alphas.size() == 3);
    JAGE_CHECK(w.entity_count() == 0 && w.pending_command_count() != 0);
    const std::uint32_t tick = w.tick();
    JAGE_CHECK(s.step_once() == 1 && w.entity_count() == 1 && w.pending_command_count() == 0);
    e::Query markers(w, e::QueryDesc{{e::type_id<SimTestMarker>()}, {}, {}, {}, false});
    markers.each_chunk([&](e::ChunkView& v) {
        JAGE_CHECK(v.get_read<SimTestMarker>()[0].value == 7 && v.change_version(e::type_id<SimTestMarker>()) == tick + 1);
    });
}

JAGE_TEST(control, time_statics_time_scale_time_fixed_delta_and_capture_framerate) {
    e::World w;
    sim::Simulation s(w, 100, kEpoch);
    JAGE_CHECK(s.fixed_delta() == 0.01 && s.time_scale() == 1.0 && s.elapsed_seconds() == 0.0);
    // timeScale 0.25 is the exact scale 1/4: four 10 ms frames run one step
    JAGE_CHECK(s.set_time_scale(0.25) && s.scale_num() == 1 && s.scale_den() == 4 && s.time_scale() == 0.25);
    std::uint32_t steps = 0;
    for (int i = 0; i < 4; ++i) steps += s.frame(10 * kMs).steps;
    JAGE_CHECK(steps == 1 && s.elapsed_seconds() == 0.01);
    // 0 pauses and any other value resumes; refused values change nothing
    JAGE_CHECK(s.set_time_scale(0.0) && s.paused() && s.time_scale() == 0.0 && s.frame(10 * kMs).steps == 0);
    JAGE_CHECK(s.set_time_scale(2.5) && !s.paused() && s.scale_num() == 5 && s.scale_den() == 2);
    JAGE_CHECK(!s.set_time_scale(-1.0) && !s.set_time_scale(1e7) && !s.set_time_scale(0.0000001) && !s.set_time_scale(999999.5) && s.time_scale() == 2.5);
    // captureFramerate 50: every frame is 20 ms of real time whatever the driver passes
    JAGE_CHECK(s.set_time_scale(1.0));
    s.set_capture_framerate(50);
    const std::uint64_t before = s.step();
    for (int i = 0; i < 5; ++i) (void)s.frame(1);
    JAGE_CHECK(s.capture_framerate() == 50 && s.step() - before == 10);
    s.set_capture_framerate(0);
    JAGE_CHECK(s.frame(10 * kMs).steps == 1);
}

// A networked client takes its server's step number (manual 17, "A step with another number")
JAGE_TEST(control, a_step_with_another_number_keeps_periods_pace_and_the_worlds_own_time) {
    struct Seen {
        std::uint64_t step = 0, cycle = 0;
        double elapsed = 0;
    };
    struct Rig {
        sim::Simulation* s = nullptr;
        std::uint64_t to = 0;
        std::vector<Seen> every, predicted, tenth;
        static void note(std::vector<Seen>& into, const sim::Tick& t) { into.push_back({t.step, t.cycle, t.elapsed}); }
    } rig;
    e::World w;
    sim::Simulation s(w, 100, kEpoch);
    rig.s = &s;
    const auto add = [&](std::string_view name, sim::Group g, std::uint32_t hz, std::uint32_t phase, void (*fn)(e::World&, const sim::Tick&, void*)) {
        sim::System y;
        y.name = name;
        y.group = g;
        y.hz = hz;
        y.phase = phase;
        y.order = g == sim::Group::Input ? -1 : 0;
        y.main = fn;
        y.user = &rig;
        JAGE_CHECK(s.add(std::move(y)) != sim::kNoSystem);
    };
    add("follow", sim::Group::Input, 0, 0, [](e::World&, const sim::Tick&, void* user) {
        Rig& r = *static_cast<Rig*>(user);
        if (r.to != 0) r.s->follow_step(std::exchange(r.to, 0));
    });
    add("predicted", sim::Group::Predicted, 0, 0, [](e::World&, const sim::Tick& t, void* user) { Rig::note(static_cast<Rig*>(user)->predicted, t); });
    add("every", sim::Group::Simulation, 0, 0, [](e::World&, const sim::Tick& t, void* user) { Rig::note(static_cast<Rig*>(user)->every, t); });
    add("tenth", sim::Group::Simulation, 10, 3, [](e::World&, const sim::Tick& t, void* user) { Rig::note(static_cast<Rig*>(user)->tenth, t); });
    // thirty days on, back to an earlier step, over the 32 bits of a tick, and one step again under its own number
    std::uint32_t steps = 0;
    for (const std::uint64_t to : {std::uint64_t{0}, std::uint64_t{259'200'007}, std::uint64_t{40}, (std::uint64_t{1} << 32) + 3, std::uint64_t{9}}) {
        rig.to = to;
        for (int i = 0; i < 25; ++i) steps += s.frame(10 * kMs).steps;
        if (to != 0) JAGE_CHECK(s.step() == to + 24 && s.now_ns() == s.clock().utc_ns(to + 24));
    }
    JAGE_CHECK(steps == 125 && rig.every.size() == 125 && rig.predicted.size() == 125 && s.stats().steps == 125);
    double worst = 0;
    for (std::size_t i = 0; i < rig.every.size(); ++i) {
        JAGE_CHECK(rig.predicted[i].step == rig.every[i].step && rig.predicted[i].elapsed == static_cast<double>(s.clock().elapsed_ns(rig.predicted[i].step)) / 1e9);
        worst = std::max(worst, std::abs(rig.every[i].elapsed - static_cast<double>(i + 1) * 0.01));
    }
    std::printf("    125 steps over four jumps: the world's own time is off by %.1e s at most\n", worst);
    const auto near = [](double a, double b) { return std::abs(a - b) < 1e-6; };
    JAGE_CHECK(near(worst, 0) && near(s.elapsed_seconds(), 1.25));
    // each run lies on the period and none came twice in a step
    for (std::size_t i = 0; i < rig.tenth.size(); ++i) {
        const Seen& t = rig.tenth[i];
        JAGE_CHECK((t.step - 1) % 10 == 3 && t.cycle == (t.step - 4) / 10 && (i == 0 || t.step != rig.tenth[i - 1].step));
    }
    JAGE_CHECK(rig.tenth.size() >= 10 && rig.tenth.size() <= 15);
    // the step a jump passes counts as reached
    s.stop_at(50);
    s.follow_step(1000);
    JAGE_CHECK(s.step() == 999 && s.frame(10 * kMs).stopped && s.paused() && s.step() == 999);
}

// Bug: a capture rate that does not divide a second counted 16,666,666 ns a frame at 60 Hz, so a 60 Hz simulation took no step on
// frame 2 and stayed one behind; --fixed-hz runs the same.
JAGE_TEST(control, a_sixty_hertz_capture_takes_one_step_every_frame) {
    e::World w;
    sim::Simulation s(w, 60, kEpoch);
    s.set_capture_framerate(60);
    bool each = true;
    for (int i = 0; i < 600; ++i) each = each && s.frame(1).steps == 1;
    JAGE_CHECK(each && s.step() == 600 && s.elapsed_seconds() == 10.0);
    JAGE_CHECK(sim::nth_frame_ns(1, 60) == 16'666'666 && sim::nth_frame_ns(2, 60) == 16'666'667 && sim::nth_frame_ns(3, 60) == 16'666'667);
    JAGE_CHECK(s.frame_seconds() == 1.0 / 60.0);
    // a paused frame and a step run by hand shift the frames against the steps; a script setting the same rate every frame changes nothing
    s.pause(true);
    (void)s.frame(1);
    s.pause(false);
    (void)s.run(1);
    for (int i = 0; i < 300; ++i) {
        s.set_capture_framerate(60);
        each = each && s.frame(1).steps == 1;
    }
    JAGE_CHECK(each && s.step() == 901);
}

// Bug: the nanosecond of slack stood in scaled time, while the frames' floors leave up to a real nanosecond each: at scale 3 the
// first frame reached 49,999,998 + 1 ns, before step 3 at 50,000,000, and 60 Hz frames took 2, 4, 3 steps instead of 3, 3, 3.
JAGE_TEST(control, a_captured_frame_takes_its_exact_share_of_steps_at_every_scale) {
    for (const auto& [num, den] : {std::pair<std::uint32_t, std::uint32_t>{1, 2}, {1, 1}, {2, 1}, {3, 1}, {5, 2}}) {
        for (const std::uint32_t base : {60u, 30u}) {
            e::World w;
            sim::Simulation s(w, base, kEpoch);
            s.set_capture_framerate(60);
            s.pacing.step_budget_ns = std::numeric_limits<std::int64_t>::max();
            JAGE_CHECK(s.set_scale(num, den));
            std::uint64_t wrong = 0, first = 0;
            for (std::uint64_t n = 1; n <= 216'000; ++n) {  // an hour of 60 Hz frames
                const std::uint64_t share = n * num * base / (60u * den) - (n - 1) * num * base / (60u * den);
                if (s.frame(1).steps != share && wrong++ == 0) first = n;
            }
            std::printf("scale %u/%u, %u Hz: %llu of 216000 frames off their share, the first %llu\n", num, den, base, static_cast<unsigned long long>(wrong),
                        static_cast<unsigned long long>(first));
            JAGE_CHECK(wrong == 0 && s.step() == 216'000ull * num * base / (60u * den));
        }
    }
}

JAGE_TEST(control, non_integral_rates) {
    // 30 Hz base, 60 fps frames of 16 666 667 ns: after 600 frames exactly floor(600 * 16666667 * 30 / 10^9) = 300 steps
    e::World w;
    sim::Simulation s(w, 30, 0);
    std::uint64_t steps = 0;
    for (int i = 0; i < 600; ++i) steps += s.frame(16'666'667).steps;
    JAGE_CHECK(steps == 300 && s.step() == 300 && s.now_ns() == 10'000'000'000);
    // 10^6 frames: the target never drifts from the integer sum of the frame times
    for (int i = 0; i < 1'000'000; ++i) (void)s.frame(16'666'667);
    JAGE_CHECK(s.step() == s.clock().steps_within(1'000'600LL * 16'666'667));
}

JAGE_TEST(control, paced) {
    e::World w;
    sim::Simulation s(w, 100, kEpoch);
    const std::int64_t t0 = jage::platform::monotonic_ns();
    const sim::PacedResult r = s.run_paced(20);
    const std::int64_t wall = jage::platform::monotonic_ns() - t0;
    std::printf("    20 paced steps at 100 Hz: %.1f ms wall, late mean %lld us, p99 %lld us, max %lld us\n", static_cast<double>(wall) / 1e6,
                static_cast<long long>(r.mean_late_ns / 1000), static_cast<long long>(r.p99_late_ns / 1000), static_cast<long long>(r.max_late_ns / 1000));
    JAGE_CHECK(r.steps == 20 && s.step() == 20 && wall >= 200 * kMs);
    // at scale 4 the same 20 steps take a quarter of the wall time
    JAGE_CHECK(s.set_scale(4));
    const std::int64_t t1 = jage::platform::monotonic_ns();
    JAGE_CHECK(s.run_paced(20).steps == 20);
    JAGE_CHECK(jage::platform::monotonic_ns() - t1 >= 50 * kMs);
    s.stop_at(45);
    const sim::PacedResult stop = s.run_paced(100);
    JAGE_CHECK(stop.stopped && stop.steps == 5 && s.paused());
}

// A host's hold stands frames without touching the game's pause, scale or TimeState; a held frame counts no frame or Presentation time.
JAGE_TEST(control, a_hosts_hold_stands_frames_and_leaves_the_games_pause_scale_and_time_state) {
    struct Seen {
        double dt = -1;
        std::int64_t dt_ns = -1;
        static void main(e::World&, const sim::Tick& t, void* user) {
            static_cast<Seen*>(user)->dt = t.dt;
            static_cast<Seen*>(user)->dt_ns = t.dt_ns;
        }
    };
    e::World w;
    sim::Simulation s(w, 100, kEpoch);
    Seen seen;
    JAGE_CHECK(s.add(sim::System{"present", "test", sim::Group::Presentation, 0, 0, 0, nullptr, {}, {}, nullptr, &Seen::main, &seen}) != sim::kNoSystem);
    for (int i = 0; i < 5; ++i) JAGE_CHECK(s.frame(10 * kMs).steps == 1);
    JAGE_CHECK(s.step() == 5 && seen.dt == 0.01 && seen.dt_ns == 10 * kMs);
    s.set_hold(true);
    std::uint32_t steps = 0;
    for (int i = 0; i < 200; ++i) steps += s.frame(10 * kMs).steps;
    JAGE_CHECK(steps == 0 && s.step() == 5 && s.held());
    JAGE_CHECK(s.time_scale() == 1.0 && !s.paused() && !s.state().paused);
    JAGE_CHECK(s.frame_seconds() == 0.0 && seen.dt == 0.0 && seen.dt_ns == 0);
    const std::uint64_t clamped = s.stats().clamped_frames;
    JAGE_CHECK(s.frame(1'000 * kMs).steps == 0 && s.stats().clamped_frames == clamped);
    // released: one normal frame, no catch-up of the held seconds
    s.set_hold(false);
    JAGE_CHECK(s.frame(10 * kMs).steps == 1 && s.step() == 6 && s.frame_seconds() == 0.01 && seen.dt == 0.01);
    // the release of a hold does not lift the game's pause, which keeps real Presentation time
    JAGE_CHECK(s.set_time_scale(0));
    s.set_hold(true);
    s.set_hold(false);
    JAGE_CHECK(s.frame(10 * kMs).steps == 0 && s.time_scale() == 0.0 && seen.dt == 0.01);
    // held under a capture rate
    JAGE_CHECK(s.set_time_scale(1));
    s.set_capture_framerate(50);
    s.set_hold(true);
    JAGE_CHECK(s.frame(10 * kMs).steps == 0 && s.frame_seconds() == 0.0 && seen.dt == 0.0);
    // explicit drivers step regardless
    JAGE_CHECK(s.step_once() == 1 && s.step() == 7);
}


namespace {
struct StepsAfter {
    sim::Simulation* sim = nullptr;
    std::vector<std::uint32_t> seen;
    static void main(e::World&, const sim::Tick&, void* user) {
        auto& self = *static_cast<StepsAfter*>(user);
        self.seen.push_back(self.sim->steps_after());
    }
};
}  // namespace

// A step knows how many steps its frame still runs: every step is a last one at one step a frame and in headless runs.
JAGE_TEST(presentation, steps_after_in_a_frame) {
    e::World w;
    sim::Simulation s(w, 100, kEpoch);
    StepsAfter r{&s, {}};
    JAGE_CHECK(s.add(sim::System{"steps-after", "test", sim::Group::Simulation, 0, 0, 0, nullptr, {}, {}, nullptr, &StepsAfter::main, &r}) != sim::kNoSystem);
    s.set_capture_framerate(100);
    (void)s.frame(0);
    (void)s.frame(0);
    JAGE_CHECK((r.seen == std::vector<std::uint32_t>{0, 0}));
    r.seen.clear();
    s.set_capture_framerate(50);
    JAGE_CHECK(s.frame(0).steps == 2);
    JAGE_CHECK((r.seen == std::vector<std::uint32_t>{1, 0}));
    r.seen.clear();
    s.set_capture_framerate(25);
    JAGE_CHECK(s.frame(0).steps == 4);
    JAGE_CHECK((r.seen == std::vector<std::uint32_t>{3, 2, 1, 0}));
    r.seen.clear();
    // the cap and a stop point shorten the plan
    s.pacing.max_steps_per_frame = 3;
    (void)s.frame(0);
    JAGE_CHECK((r.seen == std::vector<std::uint32_t>{2, 1, 0}));
    r.seen.clear();
    s.pacing.max_steps_per_frame = 0;
    s.stop_at(s.step() + 2);
    (void)s.frame(0);
    JAGE_CHECK((r.seen == std::vector<std::uint32_t>{1, 0}) && s.paused());
    r.seen.clear();
    s.pause(false);
    (void)s.run(3);
    JAGE_CHECK((r.seen == std::vector<std::uint32_t>{0, 0, 0}) && s.steps_after() == 0);
}

JAGE_TEST(presentation, alpha_read_only) {
    const Pool pool(2);
    e::World w;
    for (int i = 0; i < 10; ++i) (void)w.create<SimTestCount>();
    e::Query q(w, e::QueryDesc{{e::type_id<SimTestCount>()}, {}, {}, {}, false});
    sim::Simulation s(w, 100, kEpoch);
    Presenter p;
    double seen = 0;
    JAGE_CHECK(s.add(sim::System{"present", "test", sim::Group::Presentation, 0, 0, 0, nullptr, {}, {}, nullptr, &Presenter::main, &p}) != sim::kNoSystem);
    JAGE_CHECK(s.add(sim::System{"extract", "test", sim::Group::Presentation, 0, 0, 1, &q, {}, {}, &present_each, nullptr, &seen}) != sim::kNoSystem);
    (void)s.frame(4 * kMs);
    (void)s.frame(4 * kMs);
    (void)s.frame(4 * kMs);
    JAGE_CHECK(p.alphas.size() == 3 && p.alphas[0] == 0.4 && p.alphas[1] == 0.8 && p.steps[2] == 1 && p.alphas[2] > 0.19 && p.alphas[2] < 0.21);
    // bug: converted Presentation systems took step times the frame's seconds as their clock; Tick::elapsed is the frame's simulated time
    JAGE_CHECK(std::fabs(p.elapsed[0] - 0.004) < 1e-9 && std::fabs(p.elapsed[1] - 0.008) < 1e-9 && std::fabs(p.elapsed[2] - 0.012) < 1e-6);
    // presentation does not change the world: paused frames keep the hash; steps never run presentation
    s.pause(true);
    const std::uint64_t h = e::world_hash(w);
    for (int i = 0; i < 5; ++i) (void)s.frame(16 * kMs);
    JAGE_CHECK(e::world_hash(w) == h && p.alphas.size() == 8);
    (void)s.run(10);
    JAGE_CHECK(p.alphas.size() == 8);
    // a Presentation system that records structural changes is an Error
    sim::Simulation bad(w, 100, kEpoch);
    JAGE_CHECK(bad.add(sim::System{"records", "test", sim::Group::Presentation, 0, 0, 0, &q, {}, {}, &present_records, nullptr, nullptr}) != sim::kNoSystem);
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    (void)bad.frame(kMs);
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
}

JAGE_TEST(errors, refusals) {
    e::World w;
    e::Query q(w, e::QueryDesc{{e::type_id<SimTestCount>()}, {}, {}, {}, false});
    sim::Simulation s(w, 100, kEpoch);
    Recorder r;
    std::string error;
    const std::uint64_t before = jage::core::diagnostic_counts().error;
    JAGE_CHECK(s.add(main_system("thirty", sim::Group::Simulation, 30, 0, 0, r), &error) == sim::kNoSystem && error.find("does not divide") != std::string::npos);
    JAGE_CHECK(s.add(main_system("fast", sim::Group::Simulation, 200, 0, 0, r), &error) == sim::kNoSystem);
    JAGE_CHECK(s.add(main_system("phase", sim::Group::Simulation, 10, 10, 0, r), &error) == sim::kNoSystem && error.find("phase") != std::string::npos);
    JAGE_CHECK(s.add(main_system("", sim::Group::Simulation, 10, 0, 0, r), &error) == sim::kNoSystem);
    JAGE_CHECK(s.add(main_system("present", sim::Group::Presentation, 10, 0, 0, r), &error) == sim::kNoSystem);
    JAGE_CHECK(s.add(sim::System{"writes", "test", sim::Group::Presentation, 0, 0, 0, &q, {e::type_id<SimTestCount>()}, {}, &count_chunk<&SimTestCount::hz1>, nullptr, nullptr}, &error) == sim::kNoSystem && error.find("only reads") != std::string::npos);
    JAGE_CHECK(s.add(sim::System{"noquery", "test", sim::Group::Simulation, 0, 0, 0, nullptr, {}, {}, &count_chunk<&SimTestCount::hz1>, nullptr, nullptr}, &error) == sim::kNoSystem);
    JAGE_CHECK(s.add(sim::System{"both", "test", sim::Group::Simulation, 0, 0, 0, &q, {}, {}, nullptr, &Recorder::main, &r}, &error) == sim::kNoSystem);
    JAGE_CHECK(jage::core::diagnostic_counts().error == before + 8 && s.systems().empty());
    // a bad base rate falls back to 30 Hz with an Error
    sim::Simulation zero(w, 0, 0);
    JAGE_CHECK(zero.clock().base_hz == sim::kDefaultBaseHz && jage::core::diagnostic_counts().error == before + 9);
}

JAGE_TEST(errors, adding_or_removing_a_system_during_a_step_defers_to_end_of_step_without_stalling) {
    e::World w;
    (void)w.create<SimTestCount>();
    e::Query q(w, e::QueryDesc{{e::type_id<SimTestCount>()}, {}, {}, {}, false});
    sim::Simulation s(w, 30, kEpoch);
    struct State {
        sim::Simulation* sim = nullptr;
        int driver_runs = 0;
        int added_runs = 0;
        int removed_runs = 0;
        int released = 0;
        int released_at_remove = -1;
        bool second_remove = true;
        sim::SystemId added_id = sim::kNoSystem;
        sim::SystemId to_remove = sim::kNoSystem;
        sim::SystemId chunk_add_id = 0;
    } st{&s};
    sim::System removable;
    removable.name = "defer.removable";
    removable.group = sim::Group::Simulation;
    removable.order = 10;
    removable.main = [](e::World&, const sim::Tick&, void* user) { ++static_cast<State*>(user)->removed_runs; };
    removable.on_remove = [](void* user) { ++static_cast<State*>(user)->released; };
    removable.user = &st;
    st.to_remove = s.add(std::move(removable));
    JAGE_CHECK(st.to_remove != sim::kNoSystem);

    sim::System driver;
    driver.name = "defer.driver";
    driver.group = sim::Group::Input;
    driver.order = 0;
    driver.main = [](e::World&, const sim::Tick&, void* user) {
        auto& d = *static_cast<State*>(user);
        ++d.driver_runs;
        if (d.driver_runs == 1) {
            sim::System added;
            added.name = "defer.added";
            added.group = sim::Group::Input;
            added.order = -1;
            added.main = [](e::World&, const sim::Tick&, void* u) { ++static_cast<State*>(u)->added_runs; };
            added.user = user;
            d.added_id = d.sim->add(std::move(added));
            JAGE_CHECK(d.sim->remove(d.to_remove));
            d.released_at_remove = d.released;
            d.second_remove = d.sim->remove(d.to_remove);
        }
    };
    driver.user = &st;
    JAGE_CHECK(s.add(std::move(driver)) != sim::kNoSystem);

    // Pins: remove during step 1 skips removable immediately (removed_runs == 0), defers on_remove to step end (released_at_remove == 0, released == 1), refuses duplicate remove, and starts added on step 2.
    JAGE_CHECK(s.run(5) == 5);
    JAGE_CHECK(st.driver_runs == 5 && st.added_runs == 4 && st.removed_runs == 0 && st.released_at_remove == 0 && st.released == 1 && !st.second_remove && st.added_id != sim::kNoSystem);

    // Adding a system from a parallel chunk system is refused with an Error and does not stall stepping
    sim::System chunk_bad;
    chunk_bad.name = "defer.chunk_bad";
    chunk_bad.group = sim::Group::Simulation;
    chunk_bad.query = &q;
    chunk_bad.reads = {e::type_id<SimTestCount>()};
    chunk_bad.each = [](e::World&, e::ChunkView&, const sim::Tick&, void* user) {
        auto& d = *static_cast<State*>(user);
        sim::System inner;
        inner.name = "defer.illegal";
        inner.group = sim::Group::Simulation;
        inner.main = [](e::World&, const sim::Tick&, void*) {};
        d.chunk_add_id = d.sim->add(std::move(inner));
    };
    chunk_bad.user = &st;
    JAGE_CHECK(s.add(std::move(chunk_bad)) != sim::kNoSystem);
    const std::uint64_t errs = jage::core::diagnostic_counts().error;
    JAGE_CHECK(s.run(2) == 2);
    JAGE_CHECK(st.chunk_add_id == sim::kNoSystem && jage::core::diagnostic_counts().error >= errs + 2);
    JAGE_CHECK(st.driver_runs == 7 && st.added_runs == 6);
}

JAGE_TEST(errors, should_run_skips_main_system_without_flushing_or_counting) {
    e::World w;
    (void)w.create<SimTestCount>();
    e::Query q(w, e::QueryDesc{{e::type_id<SimTestCount>()}, {}, {}, {}, false});
    sim::Simulation s(w, 30, kEpoch);
    struct State {
        bool allow = false;
        int main_runs = 0;
        int chunk_runs = 0;
        std::uint64_t playbacks_before_second_chunk = 0;
    } st;
    sim::System c1;
    c1.name = "skip.chunk1";
    c1.group = sim::Group::Simulation;
    c1.order = 0;
    c1.query = &q;
    c1.writes = {e::type_id<SimTestCount>()};
    c1.each = [](e::World& world, e::ChunkView& v, const sim::Tick&, void* user) {
        ++static_cast<State*>(user)->chunk_runs;
        (void)world.commands().create<SimTestCount>();
        (void)v;
    };
    c1.user = &st;
    JAGE_CHECK(s.add(std::move(c1)) != sim::kNoSystem);

    sim::System main_sys;
    main_sys.name = "skip.main";
    main_sys.group = sim::Group::Simulation;
    main_sys.order = 10;
    main_sys.should_run = [](void* user) { return static_cast<const State*>(user)->allow; };
    main_sys.main = [](e::World&, const sim::Tick&, void* user) { ++static_cast<State*>(user)->main_runs; };
    main_sys.user = &st;
    JAGE_CHECK(s.add(std::move(main_sys)) != sim::kNoSystem);

    sim::System c2;
    c2.name = "skip.chunk2";
    c2.group = sim::Group::Simulation;
    c2.order = 20;
    c2.query = &q;
    c2.reads = {e::type_id<SimTestCount>()};
    c2.each = [](e::World& world, e::ChunkView&, const sim::Tick&, void* user) {
        static_cast<State*>(user)->playbacks_before_second_chunk = world.entity_count();
    };
    c2.user = &st;
    JAGE_CHECK(s.add(std::move(c2)) != sim::kNoSystem);

    // Step 1: should_run is false -> skip.main does not run, does not flush c1's commands before c2, and does not count in runs
    (void)s.run(1);
    JAGE_CHECK(st.main_runs == 0);
    JAGE_CHECK(st.playbacks_before_second_chunk == 1);
    std::uint64_t recorded_runs = ~std::uint64_t{0};
    for (const sim::SystemInfo& info : s.systems()) if (info.name == "skip.main") recorded_runs = info.runs;
    JAGE_CHECK(recorded_runs == 0);

    // Step 2: should_run is true -> skip.main runs, flushes c1's commands before c2, and counts 1 run
    st.allow = true;
    (void)s.run(1);
    JAGE_CHECK(st.main_runs == 1);
    JAGE_CHECK(st.playbacks_before_second_chunk > 2);
    for (const sim::SystemInfo& info : s.systems()) if (info.name == "skip.main") recorded_runs = info.runs;
    JAGE_CHECK(recorded_runs == 1);
}

// Acceptance: the same world hash after every step whatever drives the clock or the worker count.
JAGE_TEST(determinism, paces_sequences_workers) {
    constexpr std::uint64_t kSteps = 2000;  // 20 simulated seconds: every system ran, the census replaced bodies
    std::vector<std::uint64_t> reference;
    {
        const Pool pool(1);
        Run r("multirate", 100, 1000);
        r.w.set_phase_execution(e::PhaseExecution::Parallel);
        JAGE_CHECK(r.sim->run(kSteps) == kSteps);
        reference = r.log.hashes;
        JAGE_CHECK(reference.size() == kSteps + 1);
        std::printf("    multirate, 1000 bodies, %llu steps: %s, %zu entities, %s\n", static_cast<unsigned long long>(kSteps), e::hash_text(reference.back()).c_str(), r.w.entity_count(),
                    sim::format_utc(r.sim->now_ns()).c_str());
        for (const sim::SystemInfo& i : r.sim->systems()) if (i.name == "census") JAGE_CHECK(i.runs == 20);
    }
    for (const unsigned workers : {2u, 4u, 8u, 0u}) {
        const Pool pool(workers);
        Run r("multirate", 100, 1000);
        r.w.set_phase_execution(e::PhaseExecution::Parallel);
        (void)r.sim->run(kSteps);
        JAGE_CHECK(same(reference, r.log.hashes, "workers " + std::to_string(jage::jobs::worker_count())) && r.w.phase_stats().inline_phases == 0);
    }
    {
        const Pool pool(0);
        Run r("multirate", 100, 1000);
        r.w.set_phase_execution(e::PhaseExecution::Inline);
        (void)r.sim->run(kSteps);
        JAGE_CHECK(same(reference, r.log.hashes, "inline") && r.w.phase_stats().parallel_phases == 0 && r.w.phase_stats().inline_phases > 0);
    }
    const Pool pool(0);
    {  // real time at 1x, 60 fps
        Run r("multirate", 100, 1000);
        r.sim->stop_at(kSteps);
        while (!r.sim->paused()) (void)r.sim->frame(16'666'667);
        JAGE_CHECK(same(reference, r.log.hashes, "1x frames"));
    }
    {  // time lapse 10x at 30 fps with a step cap that drops backlog on the way
        Run r("multirate", 100, 1000);
        JAGE_CHECK(r.sim->set_scale(10));
        r.sim->pacing.max_steps_per_frame = 25;
        r.sim->stop_at(kSteps);
        while (!r.sim->paused()) (void)r.sim->frame(33'333'333);
        JAGE_CHECK(same(reference, r.log.hashes, "10x frames") && r.sim->stats().dropped_steps > 0);
    }
    {  // unbounded frames with a cap of 7 steps
        Run r("multirate", 100, 1000);
        r.sim->set_pace(sim::Pace::Unbounded);
        r.sim->pacing.max_steps_per_frame = 7;
        r.sim->stop_at(kSteps);
        while (!r.sim->paused()) (void)r.sim->frame(16'666'667);
        JAGE_CHECK(same(reference, r.log.hashes, "unbounded frames"));
    }
    {  // pause, frames while paused, single steps, run-until a step and a UTC time, a stop point in real time
        Run r("multirate", 100, 1000);
        (void)r.sim->run(123);
        r.sim->pause(true);
        for (int i = 0; i < 10; ++i) JAGE_CHECK(r.sim->frame(16'666'667).steps == 0);
        for (int i = 0; i < 5; ++i) (void)r.sim->step_once();
        JAGE_CHECK(r.sim->run_until(500) == 372);
        r.sim->stop_at(900);
        r.sim->pause(false);
        JAGE_CHECK(r.sim->set_scale(3));
        while (!r.sim->paused()) (void)r.sim->frame(16'666'667);
        JAGE_CHECK(r.sim->step() == 900);
        JAGE_CHECK(r.sim->run_until_utc(kEpoch + 15'500 * kMs) == 650 && r.sim->step() == 1550);
        r.sim->pause(false);
        for (int i = 0; i < 7; ++i) (void)r.sim->frame(10 * kMs);
        (void)r.sim->run_until(kSteps);
        JAGE_CHECK(same(reference, r.log.hashes, "pause and step sequence"));
    }
}

// The ECS determinism scenario on the clock equals `jage world` step by step: the scheduler adds no state.
JAGE_TEST(determinism, ecs_scenario_on_the_clock) {
    const Pool pool(4);
    e::ScenarioOptions o;
    o.seed = 1;
    o.entities = 2000;
    o.steps = 300;
    o.workers = 4;
    const std::vector<std::uint64_t> expected = e::run_scenario(*e::find_scenario("ecs-churn"), o);
    Run r("ecs-churn", 60, 2000, 1);
    JAGE_CHECK(r.sim->run(300) == 300);
    JAGE_CHECK(same(expected, r.log.hashes, "ecs-churn on the clock"));
}

namespace {
std::string line_with(const std::string& text, std::string_view prefix) {
    std::size_t at = 0;
    std::string last;
    while (at < text.size()) {
        const std::size_t nl = text.find('\n', at);
        const std::string line = text.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
        if (line.starts_with(prefix)) last = line;
        if (nl == std::string::npos) break;
        at = nl + 1;
    }
    return last;
}
}  // namespace

namespace {
int sample_action(std::span<const std::string_view> args) {
    return args.size() == 1 && args.front() == "sample" ? 0 : 1;
}
}  // namespace
JAGE_COMMAND("sim-inspect", "sim", "inspect a sample", "sample", &sample_action, None);
JAGE_COMMAND("sim-script", "sim", "run a sample", "sample", &sample_action, Runs);
JAGE_COMMAND("sim-external", "test", "inspect a sample", "sample", &sample_action, None);

JAGE_TEST(cli, only_sim_commands_without_project_code_run_as_actions) {
    jage::platform::ProcessResult out;
    for (const std::string_view action : {"inspect", "script", "external"}) {
        const std::string_view args[] = {"sim", action, "sample"};
        JAGE_CHECK(jage::test::run_process(jage::platform::executable_path(), args, out, action == "inspect" ? 0 : 2));
    }
}

JAGE_TEST(cli, patrol_summary_exposes_the_rows_due_on_the_last_step) {
    const std::string_view args[] = {"sim", "--scenario", "simulation-lod", "--entities", "120", "run", "30", "status"};
    jage::platform::ProcessResult out;
    JAGE_CHECK(jage::test::run_process(jage::platform::executable_path(), args, out));
    JAGE_CHECK(out.stdout_text.find("LOD rows updated 43 skipped 77") != std::string::npos);
}

// `jage sim` with a control sequence ends at the world hash of the same steps run in process.
JAGE_TEST(cli, control_sequence) {
    const std::string exe = jage::platform::executable_path();
    const std::string_view args[] = {"sim", "--scenario", "multirate", "--entities", "200", "--seed", "5", "--epoch", "2026-10-19T00:00:00Z",
                                     "run", "150", "pause", "frames", "5", "step", "3", "stop-at", "400", "resume", "pace", "realtime",
                                     "frames", "400", "pace", "unbounded", "until", "2026-10-19T00:00:05.5Z", "hash"};
    jage::platform::ProcessResult out;
    JAGE_CHECK(jage::test::run_process(exe, args, out));
    std::string expected;
    {
        Run r("multirate", 100, 200, 5);
        (void)r.sim->run(550);
        expected = e::hash_text(e::world_hash(r.w));
    }
    const std::string final_line = line_with(out.stdout_text, "step ");
    JAGE_CHECK(final_line.find("step 550 utc 2026-10-19T00:00:05.500000000Z base 100 Hz") == 0 || final_line.find("step 550 utc 2026-10-19T00:00:05.5") == 0);
    JAGE_CHECK(final_line.find("hash " + expected) != std::string::npos && line_with(out.stdout_text, "hash ") == "hash " + expected);
    JAGE_CHECK(line_with(out.stdout_text, "frames 5 ").find(": 0 steps") != std::string::npos);  // paused frames
    if (final_line.find(expected) == std::string::npos) std::printf("%s\n", out.stdout_text.c_str());
    // the per-step hashes of a short run equal the in-process log
    const std::string_view hashes[] = {"sim", "--scenario", "multirate", "--entities", "50", "--epoch", "2026-10-19T00:00:00Z", "--hashes", "run", "30"};
    JAGE_CHECK(jage::test::run_process(exe, hashes, out));
    Run r("multirate", 100, 50, 1);
    (void)r.sim->run(30);
    JAGE_CHECK(line_with(out.stdout_text, "step 30 0x") == "step 30 " + e::hash_text(r.log.hashes[30]));
    // The phases inline or on the pool end at the same hash, and the run says how its phases ran
    for (const std::string_view x : {"inline", "parallel"}) {
        const std::string_view exec[] = {"sim", "--scenario", "multirate", "--entities", "200", "--seed", "5", "--epoch", "2026-10-19T00:00:00Z", "--execution", x, "run", "550", "hash"};
        JAGE_CHECK(jage::test::run_process(exe, exec, out) && line_with(out.stdout_text, "hash ") == "hash " + expected);
        const std::string phases = line_with(out.stdout_text, "phases ");
        JAGE_CHECK(phases.starts_with("phases " + std::string(x) + ": ") && (x == "inline" ? phases.find(": 0 inline") == std::string::npos : phases.find(": 0 inline") != std::string::npos));
    }
    const std::string_view bad_exec[] = {"sim", "--execution", "fast", "run", "5"};
    JAGE_CHECK(jage::test::run_process(exe, bad_exec, out, 2));
    // listing, refusals
    const std::string_view list[] = {"sim", "scenarios"};
    JAGE_CHECK(jage::test::run_process(exe, list, out) && out.stdout_text.find("multirate") != std::string::npos && out.stdout_text.find("ecs-churn") != std::string::npos);
    const std::string_view bad[] = {"sim", "--hz", "30", "run", "5"};  // multirate needs a base rate its rates divide
    JAGE_CHECK(jage::test::run_process(exe, bad, out, 2));
    const std::string_view leap[] = {"sim", "until", "2016-12-31T23:59:60Z"};
    JAGE_CHECK(jage::test::run_process(exe, leap, out, 2));
    const std::string_view scale[] = {"sim", "--entities", "10", "scale", "2.5/1"};  // refused as sim.speed refuses it
    JAGE_CHECK(jage::test::run_process(exe, scale, out, 2));
    // a stop point at the epoch stops now: the frames after it run nothing
    const std::string_view epoch_stop[] = {"sim", "--entities", "10", "--epoch", "2026-10-19T00:00:00Z", "stop-at", "2026-10-19T00:00:00Z",
                                           "pace", "realtime", "frames", "30"};
    JAGE_CHECK(jage::test::run_process(exe, epoch_stop, out) && line_with(out.stdout_text, "frames 30 ").find(": 0 steps") != std::string::npos &&
               line_with(out.stdout_text, "step ").find("step 0 utc") == 0);
    // frames count at their capture rate: at scale 3 the first 60 Hz frame (16,666,666 ns) takes its 5 steps of 100 Hz, not 4
    const std::string_view scaled_frames[] = {"sim", "--entities", "10", "pace", "realtime", "scale", "3", "frames", "1", "60"};
    const bool scaled_ran = jage::test::run_process(exe, scaled_frames, out);
    std::printf("    %s\n", line_with(out.stdout_text, "frames 1 ").c_str());
    JAGE_CHECK(scaled_ran && line_with(out.stdout_text, "frames 1 ").find(": 5 steps") != std::string::npos);
}

namespace {
void noop_each(e::World&, e::ChunkView& v, const sim::Tick&, void*) {
    for (SimTestCount& c : v.get<SimTestCount>()) ++c.hz100;
}
// Steps per second of wall time; `cpu` gets steps per second of the calling thread's CPU time, which is the cost of the work when it runs on that thread alone.
double steps_per_second(sim::Simulation& s, std::uint64_t steps, double* cpu = nullptr) {
    const std::int64_t t0 = jage::platform::monotonic_ns(), c0 = jage::platform::thread_cpu_ns();
    (void)s.run(steps);
    const std::int64_t wall = jage::platform::monotonic_ns() - t0, busy = jage::platform::thread_cpu_ns() - c0;
    if (cpu != nullptr) *cpu = static_cast<double>(steps) / (static_cast<double>(std::max<std::int64_t>(busy, 1)) / 1e9);
    return static_cast<double>(steps) / (static_cast<double>(wall) / 1e9);
}
// Unbounded steps per second of five chunk systems at 1 to 100 Hz or all at 100 Hz, best of three.
double systems_steps_per_second(std::size_t entities, bool every_step, e::PhaseExecution execution = e::PhaseExecution::Auto, double* cpu_best = nullptr) {
    e::World w;
    w.set_phase_execution(execution);
    for (std::size_t i = 0; i < entities; ++i) (void)w.create<SimTestCount>();
    e::Query q(w, e::QueryDesc{{e::type_id<SimTestCount>()}, {}, {}, {}, false});
    sim::Simulation s(w, 100, kEpoch);
    const std::vector<e::TypeId> writes{e::type_id<SimTestCount>()};
    for (const std::uint32_t hz : {1u, 10u, 20u, 50u, 100u})
        (void)s.add(sim::System{"counting", "bench", sim::Group::Simulation, every_step ? 100u : hz, 0, 0, &q, writes, {}, &noop_each, nullptr, nullptr});
    (void)s.run(100);  // warm-up
    std::uint64_t steps = 100;
    for (;;) {  // the step count of one run: at least 0.1 s
        const std::int64_t t0 = jage::platform::monotonic_ns();
        (void)s.run(steps);
        if (jage::platform::monotonic_ns() - t0 >= 100'000'000 || steps >= (1ULL << 30)) break;
        steps *= 2;
    }
    double best = 0, best_cpu = 0;
    for (int round = 0; round < 3; ++round) {
        double cpu = 0;
        best = std::max(best, steps_per_second(s, steps, &cpu));
        best_cpu = std::max(best_cpu, cpu);
    }
    if (cpu_best != nullptr) *cpu_best = best_cpu;
    return best;
}
// A system whose rows cost `*user` dependent multiply-adds each (about 1 ns per iteration on the development Mac).
void heavy_desc(e::World&, e::ChunkView& v, void* user) {
    const std::uint32_t iters = *static_cast<const std::uint32_t*>(user);
    for (SimTestCount& c : v.get<SimTestCount>()) {
        std::uint64_t x = c.hz100 + 1;
        for (std::uint32_t i = 0; i < iters; ++i) x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        c.hz100 = x;
    }
}
// Nanoseconds per run_systems phase of one system executed as `x`, best of five.
double phase_ns(std::size_t entities, std::uint32_t iters, e::PhaseExecution x, int chain = 1) {
    e::World w;
    w.set_phase_execution(x);
    for (std::size_t i = 0; i < entities; ++i) (void)w.create<SimTestCount>();
    e::Query q(w, e::QueryDesc{{e::type_id<SimTestCount>()}, {}, {}, {}, false});
    std::vector<e::SystemDesc> systems;
    for (int i = 0; i < chain; ++i) systems.push_back(e::SystemDesc{"heavy", "bench", &q, {e::type_id<SimTestCount>()}, &heavy_desc, &iters, {}});
    const auto phases = [&](std::uint64_t n) {
        const std::int64_t t0 = jage::platform::monotonic_ns();
        for (std::uint64_t k = 0; k < n; ++k) {
            w.advance_tick();
            e::run_systems(w, systems);
            w.playback();
        }
        return jage::platform::monotonic_ns() - t0;
    };
    std::uint64_t n = 4;
    while (phases(n) < 50'000'000 && n < (1ULL << 26)) n *= 2;
    double best = 1e30;
    for (int round = 0; round < 5; ++round) best = std::min(best, static_cast<double>(phases(n)) / static_cast<double>(n));
    return best;
}
}  // namespace

// Sanitizer builds are several times slower: the bounds apply without JAGE_SIM_TEST_SANITIZED.

JAGE_TEST(bench, the_patrol_record_excludes_warmup_and_keeps_the_same_world_for_each_worker_count) {
    namespace c = jage::core;
    const auto* scene = c::find_bench_scene("sim/lod");
    JAGE_CHECK(scene != nullptr);
    if (!scene) return;
    std::string first, error;
    for (const char* workers : {"1", "4"}) {
        c::BenchOptions opts;
        opts.parameters = {{"agents", "120"}, {"workers", workers}};
        opts.steps = 30;
        opts.warmup = 7;
        c::json::Value record;
        const auto result = c::run_bench_scene(*scene, opts, record, error);
        JAGE_CHECK(result == c::BenchOutcome::Ran && c::validate_bench_record(record, error));
        if (result != c::BenchOutcome::Ran) return;
        const auto* results = record.find("results");
        JAGE_CHECK(results != nullptr && results->find("updates") != nullptr && results->find("updates")->as_string() == "1290");
        if (results == nullptr || results->find("world_hash") == nullptr) { JAGE_CHECK(false); return; }
        const auto& hash = results->find("world_hash")->as_string();
        if (first.empty()) first = hash;
        JAGE_CHECK(hash.size() == 18 && first == hash);
    }
}

JAGE_TEST(bench, simulation_lod_steps_one_hundred_thousand_patrol_agents) {
    const Pool pool(4);
    const auto measure = [] {
        e::World w;
        sim::Simulation s(w, 30, kEpoch);
        std::string error;
        auto data = sim::create_scenario("simulation-lod", s, w, 42, 100'000, error);
        JAGE_CHECK(data != nullptr);
        if (!data) return 0.0;
        const double sps = steps_per_second(s, 120);
        jage::core::json::Object result;
        data->outcome(result);
        const jage::core::json::Value doc(std::move(result));
        JAGE_CHECK(doc.find("sleeping") != nullptr && doc.find("sleeping")->as_int() == 25'000);
        JAGE_CHECK(doc.find("updates") != nullptr && doc.find("updates")->as_int() == 4'300'000);
        std::printf("    simulation LOD 100000 agents over 120 steps, %.3f ms per step, %s\n", 1000.0 / sps, jage::core::json::write(doc).c_str());
        return sps;
    };
#if !defined(JAGE_SIM_TEST_SANITIZED)
    jage::test::timing_bound("simulation LOD at 30 Hz", jage::test::Bound::AtLeast, 30.0, "steps per second", measure);
#else
    (void)measure();
#endif
}

// The step rate of an empty 100 Hz world.
JAGE_TEST(bench, steps_overhead_jitter) {
    const Pool pool(0);
    // Acceptance: at least 10^6 steps per second of an empty 100 Hz world without a sanitizer.
    const auto measure = [&] {
        e::World w;
        sim::Simulation s(w, 100, kEpoch);
        double cpu_sps = 0;
        const double sps = steps_per_second(s, 2'000'000, &cpu_sps);
        std::printf("    empty 100 Hz world, no systems: %.2f M steps per CPU second, %.2f M per wall second (acceptance: at least 1 M of CPU time)\n", cpu_sps / 1e6, sps / 1e6);
        return cpu_sps;
    };
#if !defined(JAGE_SIM_TEST_SANITIZED)
    jage::test::timing_bound("sim.bench steps of an empty 100 Hz world", jage::test::Bound::AtLeast, 1e6, "steps per CPU second", measure);
#else
    (void)measure();
#endif
}


// Steps per second of 20 entities with phases in Auto, and the dispatch cost per system.
JAGE_TEST(bench, entity_counts) {
    const Pool pool(0);
    for (const bool every_step : {false, true}) {
        const auto measure = [&] {
            double cpu_sps = 0;
            const double sps = systems_steps_per_second(20, every_step, e::PhaseExecution::Auto, &cpu_sps);
            std::printf("    five systems %s, %u workers, auto phases, 20 entities: %.0f steps per second, %.0f per CPU second of the calling thread\n", every_step ? "all at 100 Hz" : "at 1, 10, 20, 50 and 100 Hz",
                        jage::jobs::worker_count(), sps, cpu_sps);
            return cpu_sps;
        };
#if !defined(JAGE_SIM_TEST_SANITIZED)
        // Auto runs 20 entities inline on this thread: its CPU time is the whole cost
        jage::test::timing_bound(every_step ? "sim.bench five systems all at 100 Hz" : "sim.bench five systems at 1, 10, 20, 50 and 100 Hz", jage::test::Bound::AtLeast, 100'000, "steps per CPU second", measure);
#else
        (void)measure();
#endif
    }
    // Dispatch cost: five conflicting systems over one chunk each, on the pool against inline.
    const double pool_ns = phase_ns(400, 1, e::PhaseExecution::Parallel, 5), inline_ns = phase_ns(400, 1, e::PhaseExecution::Inline, 5);
    std::printf("    dispatch cost per system on %u workers: %.1f us (a chain of five one-chunk systems: %.1f us on the pool, %.1f us inline)\n", jage::jobs::worker_count(),
                (pool_ns - inline_ns) / 5e3, pool_ns / 1e3, inline_ns / 1e3);
}
