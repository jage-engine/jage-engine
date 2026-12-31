#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/version.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/sim/run.hpp"
#include "jage/test/test.hpp"

namespace {
std::atomic<bool> g_watch_alloc{false};
std::atomic<std::size_t> g_largest_alloc{0};
}  // namespace
// The allocation hook is left out of the Linux thread sanitizer build: its runtime defines these operators too, a link error there.
#if defined(__linux__)
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define JAGE_RUN_TEST_NO_ALLOC_HOOK 1
#endif
#endif
#endif
#if !defined(JAGE_RUN_TEST_NO_ALLOC_HOOK)
void* operator new(std::size_t n) {
    if (g_watch_alloc.load(std::memory_order_relaxed)) {
        std::size_t seen = g_largest_alloc.load(std::memory_order_relaxed);
        while (n > seen && !g_largest_alloc.compare_exchange_weak(seen, n, std::memory_order_relaxed)) {}
    }
    void* p = std::malloc(n == 0 ? 1 : n);
    if (p == nullptr) std::abort();
    return p;
}
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return std::malloc(n == 0 ? 1 : n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
#endif

namespace e = jage::ecs;
namespace s = jage::schema;
namespace sim = jage::sim;
namespace json = jage::core::json;

struct RunTestCargo {
    s::Buffer<std::int32_t> items{};
    s::StringId label{};
};
JAGE_COMPONENT(RunTestCargo, 1) { JAGE_FIELD(items); JAGE_FIELD(label); }
struct RunTestCounter {
    std::uint64_t value = 0;
};
JAGE_COMPONENT(RunTestCounter, 1) { JAGE_FIELD(value); }

namespace {

constexpr std::int64_t kEpoch = 1'792'368'000'000'000'000;  // 2026-10-19T00:00:00Z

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

// the world hash after every step, whatever drives the clock
struct HashObserver final : sim::StepObserver {
    std::vector<std::uint64_t> hashes;
    void before_step(sim::Simulation&, std::uint64_t) override {}
    void after_step(sim::Simulation& s, std::uint64_t) override { hashes.push_back(e::world_hash(s.world())); }
};

// "The code changed": the test-replay scenario adds one more from this step on (0: never)
std::uint64_t g_drift_from = 0;
std::string g_dataset_version = "2026.10";

// a counter in the world the main-thread system advances, and a dataset the scenario says it read
class ReplayScenario final : public sim::ScenarioData {
public:
    e::Entity holder{};
    static void step(e::World& w, const sim::Tick& t, void* user) {
        auto& d = *static_cast<ReplayScenario*>(user);
        RunTestCounter* c = w.get<RunTestCounter>(d.holder);
        c->value = c->value * 3 + t.step + (g_drift_from != 0 && t.step >= g_drift_from ? 1 : 0);
    }
};
std::unique_ptr<sim::ScenarioData> create_replay(sim::Simulation& s, e::World& w, std::uint64_t seed, std::size_t, std::string& error) {
    auto d = std::make_unique<ReplayScenario>();
    d->holder = w.create<RunTestCounter>();
    w.get<RunTestCounter>(d->holder)->value = seed;
    d->datasets.push_back(sim::DatasetRef{"test-coastline", g_dataset_version, "ODbL-1.0", "0x00000000c0a57000"});
    if (s.add(sim::System{"count", "test", sim::Group::Simulation, 0, 0, 0, nullptr, {}, {}, nullptr, &ReplayScenario::step, d.get()}, &error) == sim::kNoSystem) return nullptr;
    return d;
}
const sim::ScenarioRegistration g_replay{sim::Scenario{"test-replay", "a counter with a switch that changes its computation, and a dataset", 100, &create_replay, nullptr, {}}};

e::TypeId body_type() { return s::find_type(std::string_view("MultirateBody"))->hash; }

// the n-th live multirate body (in chunk order), or none
e::Entity pick(e::World& w, std::uint64_t n) {
    e::QueryDesc d;
    d.all = {body_type()};
    e::Query q(w, d);
    std::size_t total = 0;
    for (const e::ChunkView& v : q.chunks()) total += v.count;
    if (total == 0) return {};
    std::size_t k = static_cast<std::size_t>(n % total);
    for (const e::ChunkView& v : q.chunks()) {
        if (k < v.count) return v.entities()[k];
        k -= v.count;
    }
    return {};
}

json::Value parse(std::string_view text) {
    json::Value v;
    json::ParseError pe;
    JAGE_CHECK(json::parse(text, v, pe));
    return v;
}

void inputs_before(e::World& w, std::uint64_t step) {
    std::string error;
    e::CommandBuffer& cb = w.commands();
    if (step % 97 == 0) {
        const double v[4] = {static_cast<double>(step % 13) - 6.0, 2.5, -0.125 * static_cast<double>(step % 7), 0.75};
        cb.set(pick(w, step), body_type(), v, sizeof v);
    }
    if (step % 1000 == 0)
        JAGE_CHECK(sim::record_input(w, parse(R"({"op": "create", "components": {"MultirateBody": {"px": 3, "py": -3}, "MultirateDrive": {}, "MultirateReading": {}, "MultirateAge": {"lifespan": 40}}})"), error));
    if (step % 2500 == 0) {
        json::Value in = parse(R"({"op": "destroy"})");
        in.set("entity", json::Value(static_cast<std::int64_t>(pick(w, step / 7).id())));
        JAGE_CHECK(sim::record_input(w, in, error));
    }
    if (step % 5000 == 0) {
        RunTestCargo cargo;
        for (std::uint64_t i = 0; i < step % 9 + 1; ++i) cargo.items.push_back(static_cast<std::int32_t>(i * step));
        cargo.label = s::intern("cargo-" + std::to_string(step));
        cb.set(pick(w, step / 3), cargo);
    }
    if (step % 7919 == 0) cb.set_enabled(pick(w, step), false);
    if (step % 7920 == 0) cb.set_enabled(pick(w, step - 1), true);
}

std::unique_ptr<sim::ScenarioData> make(e::World& w, sim::Simulation& s, std::string_view scenario, std::uint64_t seed, std::size_t entities) {
    std::string error;
    std::unique_ptr<sim::ScenarioData> d = sim::create_scenario(scenario, s, w, seed, entities, error);
    JAGE_CHECK(d != nullptr);
    return d;
}

// records `steps` steps of a scenario with inputs_before (when `inputs`) between the steps
sim::Recording record(std::string_view scenario, std::uint64_t steps, std::size_t entities, bool inputs, const sim::RecordOptions& o, std::vector<std::uint64_t>* hashes = nullptr,
                      e::PhaseExecution execution = e::PhaseExecution::Auto) {
    e::World w;
    w.set_phase_execution(execution);
    sim::Simulation s(w, sim::scenario_base_hz(scenario), kEpoch);
    const std::unique_ptr<sim::ScenarioData> d = make(w, s, scenario, 7, entities);
    std::string error;
    std::unique_ptr<sim::Recorder> rec = sim::Recorder::start(s, d.get(), o, error);
    JAGE_CHECK(rec != nullptr);
    for (std::uint64_t k = 1; k <= steps; ++k) {
        if (inputs) inputs_before(w, k);
        (void)s.step_once();
        if (hashes != nullptr) hashes->push_back(e::world_hash(w));
    }
    sim::Recording r;
    JAGE_CHECK(rec->finish(r, error));
    return r;
}

std::unique_ptr<sim::Replay> open(sim::Recording r, const sim::ReplayOptions& o = {}) {
    std::string error;
    std::unique_ptr<sim::Replay> rp = sim::Replay::open(std::move(r), o, error);
    if (rp == nullptr) std::printf("    open: %s\n", error.c_str());
    JAGE_CHECK(rp != nullptr);
    return rp;
}

// the manifest's text before its section "recording" (job workers and phase execution), and that section
std::string identity_text(const std::string& manifest) {
    const std::size_t at = manifest.find(",\n  \"recording\": {");
    JAGE_CHECK(at != std::string::npos);
    return at == std::string::npos ? manifest : manifest.substr(0, at);
}
std::string recording_text(const std::string& manifest) {
    const std::size_t at = manifest.find(",\n  \"recording\": {");
    return at == std::string::npos ? std::string() : manifest.substr(at);
}

}  // namespace

JAGE_TEST(record, hundred_thousand_steps_with_inputs_replay_identically) {
    // a sanitizer build records a tenth of the steps with the same keyframe count, seek targets and replay checks
    const std::uint64_t kSteps = jage::test::sanitized() ? 10'000 : 100'000, kScale = 100'000 / kSteps;
    const Pool pool(0);
    std::vector<std::uint64_t> reference;
    {
        e::World w;
        sim::Simulation s(w, 100, kEpoch);
        const std::unique_ptr<sim::ScenarioData> d = make(w, s, "multirate", 7, 64);
        HashObserver h;
        s.set_observer(&h);
        for (std::uint64_t k = 1; k <= kSteps; ++k) {
            inputs_before(w, k);
            (void)s.step_once();
        }
        reference = std::move(h.hashes);
    }
    JAGE_CHECK(reference.size() == kSteps);
    sim::RecordOptions o;
    o.keyframe_every = 10'000 / kScale;
    const std::int64_t t0 = jage::platform::monotonic_ns();
    sim::Recording r = record("multirate", kSteps, 64, true, o);
    const std::int64_t t1 = jage::platform::monotonic_ns();
    const sim::RunManifest& m = r.manifest;
    JAGE_CHECK(m.first_step == 0 && m.last_step == kSteps && m.keyframes.size() == 11 && m.keyframes.back().step == kSteps);
    JAGE_CHECK(m.scenario == "multirate" && m.seed == 7 && m.entities == 64 && m.base_hz == 100 && m.epoch_ns == kEpoch);
    JAGE_CHECK(m.engine_commit == jage::core::build_commit() && m.engine_version == jage::core::version_string() && m.compiler == jage::core::build_compiler());
    JAGE_CHECK(m.final_hash == reference.back());
    std::printf("    recorded %llu steps with inputs on %llu: log %llu bytes (%.2f per step), %zu keyframes, %.2f s\n", static_cast<unsigned long long>(kSteps),
                static_cast<unsigned long long>(m.input_steps), static_cast<unsigned long long>(m.log_bytes), static_cast<double>(m.log_bytes) / static_cast<double>(kSteps), m.keyframes.size(),
                static_cast<double>(t1 - t0) / 1e9);
    JAGE_CHECK(m.input_steps > 1000 / kScale);
    std::unique_ptr<sim::Replay> rp = open(std::move(r));
    // the recording's hash sequence is the unrecorded run's
    bool same = true;
    for (std::uint64_t k = 1; k <= kSteps && same; ++k) {
        std::uint64_t h = 0;
        same = rp->log().hash_at(k, h) && h == reference[static_cast<std::size_t>(k - 1)];
    }
    JAGE_CHECK(same);
    JAGE_CHECK(rp->differences().empty());
    std::string error;
    JAGE_CHECK(rp->build(error));
    HashObserver replayed;
    struct Tee final : sim::StepObserver {
        sim::StepObserver* a = nullptr;
        HashObserver* b = nullptr;
        void before_step(sim::Simulation& s, std::uint64_t k) override { a->before_step(s, k); }
        void after_step(sim::Simulation& s, std::uint64_t k) override { a->after_step(s, k); b->after_step(s, k); }
    } tee;
    tee.a = rp.get();
    tee.b = &replayed;
    rp->simulation()->set_observer(&tee);
    JAGE_CHECK(rp->run_to_end() == kSteps);
    rp->simulation()->set_observer(rp.get());
    JAGE_CHECK(!rp->diverged() && rp->checked_steps() == kSteps && rp->applied_inputs() == m.input_steps && rp->dropped_host_records() == 0);
    JAGE_CHECK(replayed.hashes == reference);
    // seeks: forwards from the end needs a keyframe, backwards, onto a keyframe, the start, the end, twice the same
    for (const std::uint64_t target : {73'000 / kScale, 12'345 / kScale, 70'000 / kScale, 73'000 / kScale, std::uint64_t{0}, kSteps - 1, kSteps, 73'000 / kScale}) {
        const std::int64_t s0 = jage::platform::monotonic_ns();
        JAGE_CHECK(rp->seek(target, error));
        const std::int64_t s1 = jage::platform::monotonic_ns();
        const std::uint64_t now = e::world_hash(*rp->world());
        JAGE_CHECK(rp->simulation()->step() == target);
        JAGE_CHECK(now == (target == 0 ? rp->manifest().start_hash : reference[static_cast<std::size_t>(target - 1)]));
        std::printf("    seek %llu: %.1f ms\n", static_cast<unsigned long long>(target), static_cast<double>(s1 - s0) / 1e6);
    }
    JAGE_CHECK(!rp->diverged());
}

JAGE_TEST(record, same_bytes_for_any_workers_and_execution) {
    sim::RecordOptions o;
    o.keyframe_every = 700;
    sim::Recording reference;
    struct Mode { unsigned workers; e::PhaseExecution execution; };
    for (const Mode md : {Mode{1, e::PhaseExecution::Inline}, Mode{2, e::PhaseExecution::Parallel}, Mode{0, e::PhaseExecution::Auto}, Mode{0, e::PhaseExecution::Auto}}) {
        const Pool pool(md.workers);
        sim::Recording r = record("multirate", 3000, 300, true, o, nullptr, md.execution);
        if (reference.log.empty()) { reference = std::move(r); continue; }
        JAGE_CHECK(r.log == reference.log);
        JAGE_CHECK(r.keyframes.size() == reference.keyframes.size());
        for (std::size_t i = 0; i < r.keyframes.size() && i < reference.keyframes.size(); ++i)
            JAGE_CHECK(std::equal(r.keyframes[i]->bytes().begin(), r.keyframes[i]->bytes().end(), reference.keyframes[i]->bytes().begin(), reference.keyframes[i]->bytes().end()));
        // the identity is byte-identical; only the section "recording" names how this recording ran
        const std::string text = sim::manifest_json(r.manifest), ref = sim::manifest_json(reference.manifest);
        JAGE_CHECK(identity_text(text) == identity_text(ref));
        JAGE_CHECK(recording_text(text).find("\"workers\": " + std::to_string(jage::jobs::worker_count())) != std::string::npos);
        JAGE_CHECK(recording_text(text).find(std::string("\"execution\": \"") + std::string(e::phase_execution_name(md.execution)) + "\"") != std::string::npos);
    }
    // the manifest reads back to the same bytes, and names no path or time
    sim::RunManifest back;
    std::string error;
    const std::string text = sim::manifest_json(reference.manifest);
    JAGE_CHECK(sim::parse_manifest(text, back, error) && sim::manifest_json(back) == text);
    JAGE_CHECK(text.find("/Volumes") == std::string::npos && text.find("/Users") == std::string::npos && text.find("/home") == std::string::npos);
    // files: written, read back, replayed; a second write into the same directory removes keyframes it does not list
    const jage::test::TempDir dir_tmp_1("simrun", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(write_recording(dir, reference, error));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(dir, "keyframes/000000099999.jagesnap"), std::vector<std::uint8_t>{1, 2, 3}));
    JAGE_CHECK(write_recording(dir, reference, error));
    JAGE_CHECK(!jage::platform::exists(jage::platform::join(dir, "keyframes/000000099999.jagesnap")));
    sim::Recording read;
    JAGE_CHECK(sim::read_recording(dir, read, error) && read.log == reference.log && sim::manifest_json(read.manifest) == text);
    std::unique_ptr<sim::Replay> rp = open(std::move(read));
    JAGE_CHECK(rp->build(error));
    (void)rp->run_to_end();
    JAGE_CHECK(!rp->diverged() && rp->checked_steps() == 3000 && e::world_hash(*rp->world()) == rp->manifest().final_hash);
    (void)jage::platform::remove_directory(dir);
}

JAGE_TEST(record, any_driver_records_and_replays) {
    std::string error;
    sim::Recording framed;
    std::vector<std::uint64_t> framed_hashes;
    {
        e::World w;
        sim::Simulation s(w, 100, kEpoch);
        const std::unique_ptr<sim::ScenarioData> d = make(w, s, "multirate", 3, 120);
        s.set_pace(sim::Pace::RealTime);
        (void)s.set_scale(7, 1);
        sim::RecordOptions o;
        o.keyframe_every = 500;
        std::unique_ptr<sim::Recorder> rec = sim::Recorder::start(s, d.get(), o, error);
        JAGE_CHECK(rec != nullptr);
        HashObserver none;
        for (int f = 0; f < 400; ++f) {
            if (f % 9 == 0) inputs_before(w, 1000);  // a create between frames
            if (f % 5 == 0) inputs_before(w, 97);    // a push
            if (f == 200) s.pause(true);
            if (f == 210) (void)s.step_once();
            if (f == 220) s.pause(false);
            (void)s.frame(16'666'667);
        }
        JAGE_CHECK(rec->finish(framed, error));
        JAGE_CHECK(framed.manifest.last_step > 1000 && framed.manifest.input_steps > 50);
    }
    std::unique_ptr<sim::Replay> rp = open(framed);
    JAGE_CHECK(rp->build(error));
    (void)rp->run_to_end();
    JAGE_CHECK(!rp->diverged() && rp->simulation()->step() == rp->last_step() && rp->checked_steps() == rp->last_step());
    // a run() recording through frames: real time at scale 3, then unbounded frames
    sim::RecordOptions o;
    o.keyframe_every = 400;
    std::unique_ptr<sim::Replay> fr = open(record("multirate", 1500, 120, true, o));
    JAGE_CHECK(fr->build(error));
    fr->simulation()->set_pace(sim::Pace::RealTime);
    (void)fr->simulation()->set_scale(3, 1);
    for (int f = 0; f < 200; ++f) (void)fr->simulation()->frame(16'666'667);
    fr->simulation()->set_pace(sim::Pace::Unbounded);
    for (int f = 0; f < 10000 && fr->simulation()->step() < fr->last_step(); ++f) (void)fr->simulation()->frame(16'666'667);
    JAGE_CHECK(!fr->diverged() && fr->simulation()->step() == 1500 && fr->checked_steps() == 1500 && fr->simulation()->paused());
}

JAGE_TEST(replay, version_differences_and_first_diverging_step) {
    std::string error;
    sim::RecordOptions o;
    o.keyframe_every = 500;
    const std::vector<sim::DatasetRef> host{sim::DatasetRef{"test-ais", "2026-10-18", "proprietary", "0x1111111111111111"}};
    o.datasets = host;
    const sim::Recording base = record("test-replay", 2000, 0, false, o);
    JAGE_CHECK(base.manifest.scenario_datasets.size() == 1 && base.manifest.scenario_datasets[0].version == "2026.10" && base.manifest.host_datasets == host);
    sim::Recording changed = base;
    changed.manifest.engine_commit = "000000000000";
    changed.manifest.modules.push_back(sim::ModuleRef{"maritime", "0.3.0", "abcdef012345"});
    g_dataset_version = "2027.01";
    const std::vector<sim::DatasetRef> other{sim::DatasetRef{"test-ais", "2026-10-19", "proprietary", "0x2222222222222222"}};
    sim::ReplayOptions ro;
    ro.host_datasets = &other;
    std::unique_ptr<sim::Replay> rp = open(changed, ro);
    auto has = [&](const sim::Replay& r, std::string_view what, std::string_view recorded) {
        return std::any_of(r.differences().begin(), r.differences().end(), [&](const sim::VersionDifference& d) { return d.what == what && d.recorded == recorded; });
    };
    // before anything runs: engine and modules at open
    JAGE_CHECK(has(*rp, "engine commit", "000000000000") && has(*rp, "module maritime", "0.3.0+abcdef012345") && has(*rp, "host dataset test-ais", "2026-10-18 (proprietary, 0x1111111111111111)"));
    for (const sim::VersionDifference& d : rp->differences()) std::printf("    difference: %s: recorded %s, now %s\n", d.what.c_str(), d.recorded.c_str(), d.current.c_str());
    JAGE_CHECK(rp->build(error));
    JAGE_CHECK(has(*rp, "scenario dataset test-coastline", "2026.10 (ODbL-1.0, 0x00000000c0a57000)"));
    (void)rp->run_to_end();
    JAGE_CHECK(!rp->diverged() && rp->checked_steps() == 2000);
    sim::ReplayOptions strict;
    strict.strict = true;
    std::unique_ptr<sim::Replay> st = open(changed, strict);
    JAGE_CHECK(!st->build(error) && error.find("strict") != std::string::npos && error.find("engine commit") != std::string::npos);
    g_dataset_version = "2026.10";
    // strict without the host datasets cannot compare them: refused; with them named, nothing differs
    std::unique_ptr<sim::Replay> unnamed = open(base, strict);
    JAGE_CHECK(has(*unnamed, "host dataset test-ais", "2026-10-18 (proprietary, 0x1111111111111111)") && !unnamed->build(error));
    sim::ReplayOptions strict_named = strict;
    strict_named.host_datasets = &host;
    std::unique_ptr<sim::Replay> same = open(base, strict_named);
    JAGE_CHECK(same->differences().empty() && same->build(error));
    // the computation changes from step 777 on
    g_drift_from = 777;
    std::unique_ptr<sim::Replay> dv = open(base);
    JAGE_CHECK(dv->build(error));
    (void)dv->run_to_end();
    JAGE_CHECK(dv->diverged() && dv->divergence().step == 777 && dv->simulation()->step() == 777 && dv->checked_steps() == 776 && dv->simulation()->paused());
    std::printf("    diverged at step %llu: recorded %s, replayed %s\n", static_cast<unsigned long long>(dv->divergence().step), e::hash_text(dv->divergence().recorded).c_str(),
                e::hash_text(dv->divergence().replayed).c_str());
    sim::ReplayOptions go_on;
    go_on.stop_on_divergence = false;
    std::unique_ptr<sim::Replay> on = open(base, go_on);
    JAGE_CHECK(on->build(error));
    (void)on->run_to_end();
    JAGE_CHECK(on->divergence().step == 777 && on->simulation()->step() == 2000 && on->checked_steps() == 776);
    sim::RecordOptions every10 = o;
    every10.hash_every = 10;
    g_drift_from = 0;
    const sim::Recording sparse = record("test-replay", 2000, 0, false, every10);
    g_drift_from = 777;
    std::unique_ptr<sim::Replay> sp = open(sparse);
    JAGE_CHECK(sp->build(error));
    (void)sp->run_to_end();
    JAGE_CHECK(sp->divergence().step == 780 && sp->checked_steps() == 77);
    // a seek that a divergence stops reports the step it reached and keeps the viewer's pause state
    sp->simulation()->pause(false);
    JAGE_CHECK(!sp->seek(1600, error) && error.find("stopped at step 1510") != std::string::npos && sp->simulation()->step() == 1510 && !sp->simulation()->paused());
    sp->simulation()->pause(true);
    JAGE_CHECK(!sp->seek(1700, error) && sp->simulation()->step() == 1510 && sp->simulation()->paused());  // from the keyframe again: the diverged state is not the recording's
    g_drift_from = 0;
    JAGE_CHECK(sp->seek(1600, error) && sp->simulation()->step() == 1600 && sp->divergence().step == 780);
    std::uint64_t at1600 = 0;
    JAGE_CHECK(sp->log().hash_at(1600, at1600) && e::world_hash(*sp->world()) == at1600);
}

JAGE_TEST(replay, attach_to_host_systems) {
    struct Host {
        e::World w;
        sim::Simulation s{w, 30, kEpoch};
        e::Entity counter{};
        static void step(e::World& w, const sim::Tick& t, void* user) {
            const auto& h = *static_cast<const Host*>(user);
            RunTestCounter* c = w.get<RunTestCounter>(h.counter);
            c->value = c->value * 5 + t.step;
        }
        Host() {
            counter = w.create<RunTestCounter>();
            for (int i = 0; i < 10; ++i) (void)w.create<RunTestCounter>();
            (void)s.add(sim::System{"host-count", "test", sim::Group::Simulation, 0, 0, 0, nullptr, {}, {}, nullptr, &Host::step, this});
        }
    };
    std::string error;
    sim::Recording r;
    std::uint64_t expected = 0;
    {
        Host h;
        (void)h.s.run(10);  // recording starts mid-run, with a host record pending
        h.w.commands().set(h.counter, RunTestCounter{42});
        sim::RecordOptions o;
        o.keyframe_every = 50;
        std::unique_ptr<sim::Recorder> rec = sim::Recorder::start(h.s, nullptr, o, error);
        JAGE_CHECK(rec != nullptr);
        std::string again;
        JAGE_CHECK(sim::Recorder::start(h.s, nullptr, o, again) == nullptr && again.find("observed") != std::string::npos);
        for (int k = 0; k < 200; ++k) {
            if (k % 17 == 0) h.w.commands().destroy(e::Entity{static_cast<std::uint32_t>(1 + k % 10), 1});
            (void)h.s.step_once();
        }
        JAGE_CHECK(rec->finish(r, error));
        JAGE_CHECK(!rec->finish(r, again) && again.find("finished") != std::string::npos);
        expected = e::world_hash(h.w);
    }
    JAGE_CHECK(r.manifest.scenario.empty() && r.manifest.first_step == 10 && r.manifest.last_step == 210 && r.manifest.final_hash == expected);
    std::unique_ptr<sim::Replay> refused = open(r);
    JAGE_CHECK(!refused->build(error) && error.find("attach") != std::string::npos && error.find("host-count") != std::string::npos);
    {
        e::World other;
        sim::Simulation without(other, 30, kEpoch);  // the same clock without the host's system: refused
        JAGE_CHECK(!refused->attach(without, nullptr, error) && error.find("not the recorded ones") != std::string::npos && without.observer() == nullptr);
    }
    JAGE_CHECK(r.manifest.systems.size() == 1 && r.manifest.systems[0].name == "host-count" && r.manifest.systems[0].main);
    Host h;
    std::unique_ptr<sim::Replay> rp = open(r);
    JAGE_CHECK(rp->attach(h.s, nullptr, error));
    JAGE_CHECK(h.s.step() == 10);
    (void)h.s.run(50);
    h.w.commands().destroy(h.counter);
    (void)h.s.run(1);
    h.w.commands().destroy(h.counter);
    h.w.commands().set(h.counter, RunTestCounter{7});
    (void)rp->run_to_end();
    JAGE_CHECK(!rp->diverged() && h.s.step() == 210 && e::world_hash(h.w) == expected && rp->dropped_host_records() == 3);
    JAGE_CHECK(rp->seek(123, error) && rp->seek(10, error) && h.s.step() == 10);
    const std::uint64_t before = rp->dropped_host_records();
    JAGE_CHECK(rp->seek(110, error) && h.s.step() == 110);
    h.w.commands().destroy(h.counter);
    (void)h.s.run(1);
    JAGE_CHECK(rp->dropped_host_records() == before + 1 && !rp->diverged());
    rp.reset();
    JAGE_CHECK(h.s.observer() == nullptr);  // the replay detached
}

JAGE_TEST(replay, host_records_after_the_last_step) {
    std::string error;
    for (const std::uint64_t keyframe_every : {std::uint64_t{100}, std::uint64_t{0}}) {
        sim::Recording r;
        std::uint64_t final_hash = 0;
        {
            e::World w;
            sim::Simulation s(w, 100);
            const std::unique_ptr<sim::ScenarioData> d = make(w, s, "multirate", 2, 60);
            sim::RecordOptions o;
            o.keyframe_every = keyframe_every;
            std::unique_ptr<sim::Recorder> rec = sim::Recorder::start(s, d.get(), o, error);
            (void)s.run(300);
            inputs_before(w, 97);    // a push after the last step
            inputs_before(w, 1000);  // a create
            JAGE_CHECK(w.pending_command_count() == 6);
            final_hash = e::world_hash(w);
            JAGE_CHECK(rec->finish(r, error));
        }
        JAGE_CHECK(r.manifest.last_step == 300 && r.manifest.final_hash == final_hash && r.manifest.input_steps == 1 && r.manifest.keyframes.back().step == 300);
        JAGE_CHECK(r.manifest.keyframes.back().world_hash == final_hash);
        std::unique_ptr<sim::Replay> rp = open(r);
        JAGE_CHECK(rp->build(error));
        (void)rp->run_to_end();
        JAGE_CHECK(!rp->diverged() && rp->checked_steps() == 300 && rp->applied_inputs() == 1 && e::world_hash(*rp->world()) == final_hash);
        JAGE_CHECK(rp->seek(150, error) && rp->seek(300, error) && e::world_hash(*rp->world()) == final_hash && !rp->diverged());
        JAGE_CHECK(rp->seek(10, error) && rp->seek(300, error) && e::world_hash(*rp->world()) == final_hash && !rp->diverged());
        // the CLI's verify
        const jage::test::TempDir dir_tmp_2("simruntrail", false);
        const std::string& dir = dir_tmp_2.path();
        JAGE_CHECK(sim::write_recording(dir, r, error));
        jage::platform::ProcessResult out;
        const std::string_view verify[] = {"run", "verify", dir};
        JAGE_CHECK(jage::test::run_process(jage::platform::executable_path(), verify, out) && out.stdout_text.find("verified: 300 steps") != std::string::npos);
        (void)jage::platform::remove_directory(dir);
    }
}

JAGE_TEST(replay, host_records_without_steps) {
    std::string error;
    sim::Recording r;
    std::uint64_t final_hash = 0, start_hash = 0;
    {
        e::World w;
        sim::Simulation s(w, 100);
        const std::unique_ptr<sim::ScenarioData> d = make(w, s, "multirate", 4, 30);
        (void)s.run(7);
        start_hash = e::world_hash(w);
        std::unique_ptr<sim::Recorder> rec = sim::Recorder::start(s, d.get(), sim::RecordOptions{}, error);
        inputs_before(w, 97);
        inputs_before(w, 1000);
        final_hash = e::world_hash(w);
        JAGE_CHECK(rec->finish(r, error));
    }
    JAGE_CHECK(r.manifest.first_step == 7 && r.manifest.last_step == 7 && r.manifest.input_steps == 1 && r.manifest.keyframes.size() == 1);
    JAGE_CHECK(r.manifest.start_hash == start_hash && r.manifest.final_hash == final_hash && r.manifest.keyframes.front().world_hash == start_hash);
    std::unique_ptr<sim::Replay> rp = open(r);
    JAGE_CHECK(rp->build(error) && rp->simulation()->step() == 7 && e::world_hash(*rp->world()) == final_hash && rp->applied_inputs() == 1);
    JAGE_CHECK(rp->run_to_end() == 0 && rp->seek(7, error) && e::world_hash(*rp->world()) == final_hash && !rp->diverged());
    const jage::test::TempDir dir_tmp_3("simrunnosteps", false);
    const std::string& dir = dir_tmp_3.path();
    JAGE_CHECK(sim::write_recording(dir, r, error));
    jage::platform::ProcessResult out;
    const std::string_view verify[] = {"run", "verify", dir};
    JAGE_CHECK(jage::test::run_process(jage::platform::executable_path(), verify, out) && out.stdout_text.find("verified: 0 steps") != std::string::npos);
    (void)jage::platform::remove_directory(dir);
}

JAGE_TEST(replay, refusals) {
    std::string error;
    sim::RecordOptions o;
    o.keyframe_every = 100;
    std::unique_ptr<sim::Replay> rp = open(record("test-replay", 300, 0, false, o));
    JAGE_CHECK(!rp->seek(5, error) && error.find("build") != std::string::npos);
    JAGE_CHECK(rp->build(error) && !rp->build(error));
    JAGE_CHECK(!rp->seek(301, error) && error.find("outside") != std::string::npos);
    e::World w;
    sim::Simulation s(w);
    sim::RecordOptions zero;
    zero.hash_every = 0;
    JAGE_CHECK(sim::Recorder::start(s, nullptr, zero, error) == nullptr);
    for (const char* bad : {R"({"op": "fly"})", R"({"op": "set", "entity": "1:0", "component": "RunTestCounter"})", R"({"op": "set", "entity": 4294967296, "component": "NoSuchComponent"})",
                            R"({"op": "set", "entity": "x", "component": "RunTestCounter"})", R"({"op": "set", "entity": 4294967296, "component": "RunTestCounter", "value": {"value": "seven"}})",
                            R"({"op": "create", "components": {"RunTestCounter": 3}})", R"([1, 2])", R"({"entity": 1})"}) {
        JAGE_CHECK(!sim::record_input(w, parse(bad), error) && w.pending_command_count() == 0);
        std::printf("    %s: %s\n", bad, error.c_str());
    }
    JAGE_CHECK(sim::record_input(w, parse(R"({"op": "set", "entity": "0:1", "component": "RunTestCounter", "value": {"value": 3}})"), error) && w.pending_command_count() == 1);
}

namespace {

void fix_log_checksum(std::vector<std::uint8_t>& b) {
    const std::uint64_t head = jage::core::xxh64(b.data(), 56, sim::kRunLogChecksumSeed);
    const std::uint64_t c = jage::core::xxh64(b.data() + sim::kRunLogHeaderBytes, b.size() - sim::kRunLogHeaderBytes, head);
    std::memcpy(b.data() + 56, &c, 8);
}

// opens a recording with another log (the manifest takes its size and hash) and replays what opens; false when refused
bool replays_or_refuses(const sim::Recording& base, const std::vector<std::uint8_t>& log, std::size_t& diverged) {
    sim::Recording r = base;
    r.log = log;
    r.manifest.log_bytes = log.size();
    r.manifest.log_xxh64 = jage::core::xxh64(log.data(), log.size());
    std::string error;
    std::unique_ptr<sim::Replay> rp = sim::Replay::open(std::move(r), sim::ReplayOptions{}, error);
    if (rp == nullptr) { JAGE_CHECK(!error.empty()); return false; }
    if (!rp->build(error)) return false;
    (void)rp->run_to_end();
    diverged += rp->diverged() ? 1 : 0;
    return true;
}

}  // namespace

JAGE_TEST(runlog, truncation_and_flip_sweeps) {
    std::string error;
    sim::RecordOptions o;
    o.keyframe_every = 40;
    // short and dense: 120 steps of 20 bodies, inputs on most steps
    sim::Recording base;
    {
        e::World w;
        sim::Simulation s(w, 100, kEpoch);
        const std::unique_ptr<sim::ScenarioData> d = make(w, s, "multirate", 5, 20);
        std::unique_ptr<sim::Recorder> rec = sim::Recorder::start(s, d.get(), o, error);
        for (std::uint64_t k = 1; k <= 120; ++k) {
            if (k % 3 == 0) inputs_before(w, 97);
            if (k % 20 == 0) inputs_before(w, 5000);
            if (k % 30 == 0) inputs_before(w, 1000);
            (void)s.step_once();
        }
        JAGE_CHECK(rec->finish(base, error));
    }
    const std::vector<std::uint8_t> good = base.log;
    std::printf("    log %zu bytes, %llu input steps\n", good.size(), static_cast<unsigned long long>(base.manifest.input_steps));
    const std::uint32_t tables = [&] { std::uint32_t t = 0; std::memcpy(&t, good.data() + 64, 4); return t; }();
    const std::size_t hashes_at = 68 + tables, inputs_at = hashes_at + 120 * 8;
    // truncations: every 7th length and every length within 4 bytes of a section's start or of the end
    for (std::size_t n = 0; n < good.size(); ++n) {
        const auto near = [&](std::size_t at) { return n + 4 >= at && n <= at + 4; };
        if (n % 7 != 0 && !near(48) && !near(64) && !near(68) && !near(hashes_at) && !near(inputs_at) && n + 4 < good.size()) continue;
        std::unique_ptr<sim::RunLog> l = sim::RunLog::open(std::vector<std::uint8_t>(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(n)), error);
        JAGE_CHECK(l == nullptr && error.find("run log") == 0);
    }
    for (std::size_t i = 0; i < good.size(); i += 5) {
        std::vector<std::uint8_t> bad = good;
        bad[i] ^= 0x10;
        JAGE_CHECK(sim::RunLog::open(std::move(bad), error) == nullptr && (error.find("checksum") != std::string::npos || error.find("magic") != std::string::npos ||
                                                                          error.find("format") != std::string::npos || error.find("bytes where") != std::string::npos));
    }
    {
        std::vector<std::uint8_t> forged = good;
        forged.resize(forged.size() + (std::size_t{1} << 20), 0);
        const std::uint32_t tbl = [&] { std::uint32_t t = 0; std::memcpy(&t, forged.data() + 64, 4); return t; }();
        const std::uint64_t remaining = forged.size() - (68 + tbl + 120 * 8);
        std::memcpy(forged.data() + 40, &remaining, 8);
        const std::uint64_t total = forged.size();
        std::memcpy(forged.data() + 48, &total, 8);
        fix_log_checksum(forged);
        const std::size_t file = forged.size();
        g_largest_alloc.store(0);
        g_watch_alloc.store(true);
        std::unique_ptr<sim::RunLog> l = sim::RunLog::open(std::move(forged), error);
        g_watch_alloc.store(false);
        std::printf("    forged input count %llu over %zu bytes: largest allocation %zu bytes\n", static_cast<unsigned long long>(remaining), file, g_largest_alloc.load());
        JAGE_CHECK(l == nullptr && g_largest_alloc.load() < 6 * file);
    }
    // checksum made valid: every header byte with two patterns, then every 4th byte of the tables, hashes and inputs with the top bit
    std::size_t refused = 0, replayed = 0, diverged = 0;
    for (std::size_t i = 0; i < good.size(); ++i) {
        if (i >= 48 && i < 64) continue;  // total and checksum: covered above
        if (i >= 68 && i % 4 != 0) continue;
        for (const std::uint8_t pattern : {std::uint8_t{0x01}, std::uint8_t{0x80}}) {
            if (i >= 68 && pattern != 0x80) continue;
            std::vector<std::uint8_t> bad = good;
            bad[i] ^= pattern;
            fix_log_checksum(bad);
            if (replays_or_refuses(base, bad, diverged)) ++replayed;
            else ++refused;
        }
    }
    std::printf("    log flips with a valid checksum: %zu refused, %zu replayed (%zu reported a divergence)\n", refused, replayed, diverged);
    JAGE_CHECK(refused > 0 && replayed > 0 && diverged > 0);
    // the manifest: every character flipped
    const std::string text = sim::manifest_json(base.manifest);
    std::size_t m_refused = 0, m_replayed = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        std::string bad = text;
        bad[i] = static_cast<char>(bad[i] ^ 0x01);
        sim::Recording r = base;
        if (!sim::parse_manifest(bad, r.manifest, error)) { ++m_refused; continue; }
        std::unique_ptr<sim::Replay> rp = sim::Replay::open(std::move(r), sim::ReplayOptions{}, error);
        if (rp == nullptr || !rp->build(error)) { ++m_refused; continue; }
        (void)rp->run_to_end();
        ++m_replayed;
    }
    std::printf("    manifest flips: %zu refused, %zu replayed (texts such as the compiler or a keyframe's world hash)\n", m_refused, m_replayed);
    JAGE_CHECK(m_refused > 0);
    sim::RunManifest m;
    std::string escaped = text;
    const std::size_t at = escaped.find("\"inputs.jagerun\"");
    escaped.replace(at, 16, "\"../inputs.jagerun\"");
    JAGE_CHECK(!sim::parse_manifest(escaped, m, error) && error.find("plain file name") != std::string::npos);
    // a keyframe of another recording or a damaged one
    sim::Recording swapped = base;
    std::swap(swapped.keyframes[1], swapped.keyframes[2]);
    JAGE_CHECK(sim::Replay::open(swapped, sim::ReplayOptions{}, error) == nullptr && error.find("keyframe") != std::string::npos);
    std::vector<std::uint8_t> kf(base.keyframes[1]->bytes().begin(), base.keyframes[1]->bytes().end());
    kf[kf.size() / 2] ^= 0x04;
    JAGE_CHECK(e::Snapshot::open(kf, error) == nullptr);
    // a recording directory with a missing keyframe
    const jage::test::TempDir dir_tmp_4("simrunbad", false);
    const std::string& dir = dir_tmp_4.path();
    JAGE_CHECK(sim::write_recording(dir, base, error));
    JAGE_CHECK(jage::platform::remove_file(jage::platform::join(dir, base.manifest.keyframes[1].file)));
    sim::Recording missing;
    JAGE_CHECK(!sim::read_recording(dir, missing, error) && error.find("keyframe") != std::string::npos);
    (void)jage::platform::remove_directory(dir);
}

JAGE_TEST(runcli, record_replay_verify) {
    const std::string exe = jage::platform::executable_path();
    const jage::test::TempDir dir_tmp_5("simruncli", false);
    const std::string& dir = dir_tmp_5.path();
    JAGE_CHECK(jage::platform::create_directories(dir));
    const std::string inputs = jage::platform::join(dir, "inputs.jsonl");
    JAGE_CHECK(jage::platform::write_text(inputs,
                                          "{\"step\": 40, \"op\": \"create\", \"components\": {\"MultirateBody\": {\"px\": 1}, \"MultirateDrive\": {}, \"MultirateReading\": {}, \"MultirateAge\": {\"lifespan\": 9}}}\n"
                                          "{\"step\": 25, \"op\": \"set\", \"entity\": \"3:1\", \"component\": \"MultirateBody\", \"value\": {\"px\": 4, \"vy\": 0.5}}\n"
                                          "\n"
                                          "{\"step\": 250, \"op\": \"disable\", \"entity\": \"5:1\"}\n"
                                          "{\"step\": 251, \"op\": \"set\", \"entity\": \"6:1\", \"component\": \"RunTestCargo\", \"value\": {\"items\": [1, 2, 3], \"label\": \"cli\"}}\n"));
    const std::string a = jage::platform::join(dir, "a"), b = jage::platform::join(dir, "b");
    jage::platform::ProcessResult out;
    const std::string_view rec_a[] = {"run", "record", "--scenario", "multirate", "--entities", "200", "--seed", "4", "--steps", "400", "--keyframe-every", "150", "--inputs", inputs, "--workers", "1", "--execution", "inline", "--out", a};
    JAGE_CHECK(jage::test::run_process(exe, rec_a, out) && out.stdout_text.find("recorded multirate steps 0 to 400 inputs 4") == 0);
    const std::string_view rec_b[] = {"run", "record", "--scenario", "multirate", "--entities", "200", "--seed", "4", "--steps", "400", "--keyframe-every", "150", "--inputs", inputs, "--workers", "3", "--out", b};
    JAGE_CHECK(jage::test::run_process(exe, rec_b, out));
    std::vector<std::uint8_t> log_a, log_b;
    JAGE_CHECK(jage::platform::read_file(jage::platform::join(a, "inputs.jagerun"), log_a) && jage::platform::read_file(jage::platform::join(b, "inputs.jagerun"), log_b) && log_a == log_b);
    for (const char* kf : {"keyframes/000000000000.jagesnap", "keyframes/000000000150.jagesnap", "keyframes/000000000300.jagesnap", "keyframes/000000000400.jagesnap"}) {
        std::vector<std::uint8_t> ka, kb;
        JAGE_CHECK(jage::platform::read_file(jage::platform::join(a, kf), ka) && jage::platform::read_file(jage::platform::join(b, kf), kb) && ka == kb);
    }
    // the same run in this process: the same log bytes
    {
        e::World w;
        sim::Simulation s(w, 100);
        const std::unique_ptr<sim::ScenarioData> d = make(w, s, "multirate", 4, 200);
        sim::RecordOptions o;
        o.keyframe_every = 150;
        std::string error;
        std::unique_ptr<sim::Recorder> rec = sim::Recorder::start(s, d.get(), o, error);
        for (std::uint64_t k = 1; k <= 400; ++k) {
            if (k == 25) JAGE_CHECK(sim::record_input(w, parse(R"({"op": "set", "entity": "3:1", "component": "MultirateBody", "value": {"px": 4, "vy": 0.5}})"), error));
            if (k == 40) JAGE_CHECK(sim::record_input(w, parse(R"({"op": "create", "components": {"MultirateBody": {"px": 1}, "MultirateDrive": {}, "MultirateReading": {}, "MultirateAge": {"lifespan": 9}}})"), error));
            if (k == 250) JAGE_CHECK(sim::record_input(w, parse(R"({"op": "disable", "entity": "5:1"})"), error));
            if (k == 251) JAGE_CHECK(sim::record_input(w, parse(R"({"op": "set", "entity": "6:1", "component": "RunTestCargo", "value": {"items": [1, 2, 3], "label": "cli"}})"), error));
            (void)s.step_once();
        }
        sim::Recording r;
        JAGE_CHECK(rec->finish(r, error) && r.log == log_a);
    }
    const std::string_view replay[] = {"run", "replay", a, "--workers", "2"};
    JAGE_CHECK(jage::test::run_process(exe, replay, out) && out.stdout_text.find("versions: identical to the recording") != std::string::npos &&
               out.stdout_text.find("identical to the recording\n") != std::string::npos && out.stdout_text.find("400 checked steps matched") != std::string::npos);
    const std::string_view verify[] = {"run", "verify", b};
    JAGE_CHECK(jage::test::run_process(exe, verify, out) && out.stdout_text.find("verified: 400 steps, 400 hashes, 4 keyframes") != std::string::npos);
    const std::string_view seek[] = {"run", "replay", a, "--seek", "273"};
    JAGE_CHECK(jage::test::run_process(exe, seek, out));
    const std::size_t s = out.stdout_text.find("seek 273 hash ");
    JAGE_CHECK(s != std::string::npos && out.stdout_text.substr(s + 14, 18) == out.stdout_text.substr(out.stdout_text.find(" recorded ", s) + 10, 18));
    // another engine commit: reported first, the replay identical; strict refuses
    std::string manifest;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(a, "manifest.json"), manifest));
    const std::string commit = "\"commit\": \"" + std::string(jage::core::build_commit()) + "\"";
    const std::size_t c = manifest.find(commit);
    JAGE_CHECK(c != std::string::npos);
    manifest.replace(c, commit.size(), "\"commit\": \"000000000000\"");
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(a, "manifest.json"), manifest));
    JAGE_CHECK(jage::test::run_process(exe, replay, out));
    const std::size_t diff = out.stdout_text.find("version difference: engine commit: recorded 000000000000, now " + std::string(jage::core::build_commit()));
    const std::size_t result = out.stdout_text.find("replayed to step 400");
    JAGE_CHECK(diff != std::string::npos && result != std::string::npos && diff < result && out.stdout_text.find("identical to the recording\n") != std::string::npos);
    const std::string_view strict[] = {"run", "replay", a, "--strict"};
    JAGE_CHECK(jage::test::run_process(exe, strict, out, 2) && out.stdout_text.find("strict") != std::string::npos);
    // a damaged log
    std::vector<std::uint8_t> damaged = log_a;
    damaged[damaged.size() - 3] ^= 0x20;
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(b, "inputs.jagerun"), damaged));
    JAGE_CHECK(jage::test::run_process(exe, verify, out, 2) && out.stdout_text.find("XXH64") != std::string::npos);
    const std::string_view no_out[] = {"run", "record", "--scenario", "multirate"};
    JAGE_CHECK(jage::test::run_process(exe, no_out, out, 2));
    (void)jage::platform::remove_directory(dir);
}

// --project needs the script services' project binder: a program without them refuses it with the reason and exit code 2.
JAGE_TEST(runcli, project_without_the_script_services_is_refused) {
    const std::string exe = jage::platform::executable_path();
    const jage::test::TempDir tmp("simrunproject");
    const std::string project = jage::platform::join(tmp.path(), "game");
    JAGE_CHECK(jage::platform::create_directories(project));
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(project, "project.json"), R"({"format": "jage-project", "version": 1, "name": "P", "documents": [], "settings": {}})"));
    const std::string out_dir = jage::platform::join(tmp.path(), "run");
    const std::string_view record[] = {"run", "record", "--scenario", "multirate", "--entities", "10", "--steps", "5", "--out", out_dir, "--project", project};
    jage::platform::ProcessResult out;
    JAGE_CHECK(jage::test::run_process(exe, record, out, 2));
    const std::string text = out.stdout_text + out.stderr_text;
    JAGE_CHECK(text.find("--project: this build binds no project") != std::string::npos && !jage::platform::exists(out_dir));
}

JAGE_TEST(runcli, datasets_and_the_recording_section) {
    const std::string exe = jage::platform::executable_path();
    const jage::test::TempDir dir_tmp_6("simrundata", false);
    const std::string& dir = dir_tmp_6.path();
    JAGE_CHECK(jage::platform::create_directories(dir));
    const std::string data = jage::platform::join(dir, "coast.bin");
    JAGE_CHECK(jage::platform::write_text(data, "coastline 2026.1"));
    const std::string a = jage::platform::join(dir, "a"), b = jage::platform::join(dir, "b");
    jage::platform::ProcessResult out;
    const std::string_view rec_a[] = {"run", "record", "--scenario", "multirate", "--entities", "30", "--steps", "60", "--workers", "1", "--execution", "inline",
                                      "--dataset", "coast", "2026.1", "ODbL-1.0", data, "--out", a};
    JAGE_CHECK(jage::test::run_process(exe, rec_a, out));
    const std::string_view rec_b[] = {"run", "record", "--scenario", "multirate", "--entities", "30", "--steps", "60", "--workers", "3", "--execution", "parallel",
                                      "--dataset", "coast", "2026.1", "ODbL-1.0", data, "--out", b};
    JAGE_CHECK(jage::test::run_process(exe, rec_b, out));
    std::string ma, mb;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(a, "manifest.json"), ma) && jage::platform::read_text(jage::platform::join(b, "manifest.json"), mb));
    JAGE_CHECK(ma != mb && identity_text(ma) == identity_text(mb) && recording_text(ma).find("\"execution\": \"inline\"") != std::string::npos &&
               recording_text(mb).find("\"execution\": \"parallel\"") != std::string::npos);
    JAGE_CHECK(ma.find("\"hash\": \"xxh64:0x") != std::string::npos && ma.find(data) == std::string::npos && ma.find("coast.bin") == std::string::npos);
    const std::string_view same[] = {"run", "replay", a, "--dataset", "coast", "2026.1", "ODbL-1.0", data};
    JAGE_CHECK(jage::test::run_process(exe, same, out) && out.stdout_text.find("versions: identical to the recording") != std::string::npos);
    const std::string_view strict_none[] = {"run", "verify", a, "--strict"};  // strict compares every host dataset or refuses
    JAGE_CHECK(jage::test::run_process(exe, strict_none, out, 2) && out.stdout_text.find("host dataset coast") != std::string::npos &&
               out.stdout_text.find("not named for comparison") != std::string::npos);
    JAGE_CHECK(ma.find("\"params\": {}") != std::string::npos);
    const std::string c = jage::platform::join(dir, "c");
    const std::string_view rec_c[] = {"run", "record", "--scenario", "multirate", "--entities", "30", "--steps", "60", "--params", R"({"gust": 0.6})", "--out", c};
    std::string mc;
    JAGE_CHECK(jage::test::run_process(exe, rec_c, out) && jage::platform::read_text(jage::platform::join(c, "manifest.json"), mc) && mc.find("\"gust\": 0.6") != std::string::npos);
    const std::string_view verify_c[] = {"run", "verify", c};
    JAGE_CHECK(jage::test::run_process(exe, verify_c, out) && out.stdout_text.find("verified") != std::string::npos);
    const std::string_view none[] = {"run", "verify", a};
    JAGE_CHECK(jage::test::run_process(exe, none, out) && out.stdout_text.find("host datasets: 1 recorded, not compared") != std::string::npos);
    JAGE_CHECK(jage::platform::write_text(data, "coastline 2026.2"));
    JAGE_CHECK(jage::test::run_process(exe, same, out));
    const std::size_t diff = out.stdout_text.find("version difference: host dataset coast: recorded 2026.1 (ODbL-1.0, xxh64:0x");
    const std::size_t result = out.stdout_text.find("replayed to step 60");
    JAGE_CHECK(diff != std::string::npos && result != std::string::npos && diff < result);
    const std::string_view strict[] = {"run", "verify", a, "--strict", "--dataset", "coast", "2026.1", "ODbL-1.0", data};
    JAGE_CHECK(jage::test::run_process(exe, strict, out, 2) && out.stdout_text.find("host dataset coast") != std::string::npos);
    const std::string nope = jage::platform::join(dir, "nope.bin");
    const std::string_view missing[] = {"run", "verify", a, "--dataset", "coast", "2026.1", "ODbL-1.0", nope};
    JAGE_CHECK(jage::test::run_process(exe, missing, out, 2) && out.stdout_text.find("cannot read") != std::string::npos);
    (void)jage::platform::remove_directory(dir);
}
