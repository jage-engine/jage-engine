// Deterministic execution: keyed command playback, the world hash and the determinism harness.
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace e = jage::ecs;
namespace s = jage::schema;

struct DtValue { std::int64_t v = 0; };
JAGE_COMPONENT(DtValue, 1) { JAGE_FIELD(v); }
struct DtOther { std::int64_t v = 0; };
JAGE_COMPONENT(DtOther, 1) { JAGE_FIELD(v); }
struct DtBag { s::Buffer<std::int32_t> items{}; };
JAGE_COMPONENT(DtBag, 1) { JAGE_FIELD(items); }
struct DtTag {};
JAGE_COMPONENT(DtTag, 1) {}

namespace {

std::vector<std::int64_t> values_in_iteration_order(e::World& w) {
    std::vector<std::int64_t> out;
    e::Query q(w, e::QueryDesc{{e::type_id<DtValue>()}, {}, {}, {}, true});
    q.each_chunk([&](e::ChunkView& v) { for (const DtValue& x : v.get_read<DtValue>()) out.push_back(x.v); });
    return out;
}

const e::WorldHashPart* part(const e::WorldHash& h, std::string_view name) {
    for (const e::WorldHashPart& p : h.parts) if (p.name == name) return &p;
    return nullptr;
}

}  // namespace


// A requested playback is no pending command; the playback clears the request whatever it applies.
JAGE_TEST(commands, a_requested_playback_is_cleared_by_the_playback_and_counts_no_command) {
    jage::ecs::World w;
    JAGE_CHECK(!w.playback_requested());
    w.request_playback();
    JAGE_CHECK(w.playback_requested() && w.pending_command_count() == 0);
    w.playback();
    JAGE_CHECK(!w.playback_requested());
}

JAGE_TEST(commands, playback_follows_keys_not_recording_order) {
    // the same records made in two different orders give the same world: the keys decide
    auto build = [](bool reversed) {
        auto w = std::make_unique<e::World>();
        (void)w->commands().create<DtValue>();  // main thread, epoch 0: first
        w->command_barrier();
        const std::uint64_t items[] = {5, 2, 9};
        for (int k = 0; k < 3; ++k) {
            const std::uint64_t item = items[reversed ? 2 - k : k];
            const e::CommandScope scope(*w, 1, item);
            const e::Entity ph = w->commands().create<DtValue>();
            w->commands().set(ph, DtValue{static_cast<std::int64_t>(item)});
        }
        w->command_barrier();
        const e::Entity last = w->commands().create<DtValue>();  // main thread after the barrier: last
        w->commands().set(last, DtValue{100});
        w->playback();
        return w;
    };
    auto a = build(false);
    auto b = build(true);
    JAGE_CHECK(e::world_hash(*a) == e::world_hash(*b));
    // creation order: main (index 0), items 2, 5, 9 (indices 1, 2, 3), then main after the barrier
    JAGE_CHECK(a->get_read<DtValue>(e::Entity{1, 1})->v == 2 && a->get_read<DtValue>(e::Entity{2, 1})->v == 5 && a->get_read<DtValue>(e::Entity{3, 1})->v == 9);
    JAGE_CHECK(a->get_read<DtValue>(e::Entity{4, 1})->v == 100);
    JAGE_CHECK(values_in_iteration_order(*a) == (std::vector<std::int64_t>{0, 2, 5, 9, 100}));
}

JAGE_TEST(commands, placeholders_resolve_inside_their_scope_and_survive_nested_scopes) {
    e::World w;
    w.command_barrier();
    {
        const e::CommandScope outer(w, 1, 0);
        const e::Entity p = w.commands().create<DtValue>();
        {
            const e::CommandScope nested(w, 2, 0);  // a chunk call helping another chunk while it waits
            const e::Entity q = w.commands().create<DtValue>();
            w.commands().set(q, DtValue{2});
        }
        w.commands().set(p, DtValue{1});  // the outer scope's placeholder still resolves to the outer create
        w.commands().add(p, e::type_id<DtTag>());
    }
    w.playback();
    JAGE_CHECK(w.entity_count() == 2);
    JAGE_CHECK(w.get_read<DtValue>(e::Entity{0, 1})->v == 1 && w.has<DtTag>(e::Entity{0, 1}));
    JAGE_CHECK(w.get_read<DtValue>(e::Entity{1, 1})->v == 2 && !w.has<DtTag>(e::Entity{1, 1}));
    // the main thread's placeholders live until the playback, across barriers
    const e::Entity m = w.commands().create<DtValue>();
    w.command_barrier();
    w.commands().set(m, DtValue{7});
    w.playback();
    JAGE_CHECK(w.get_read<DtValue>(e::Entity{2, 1})->v == 7);
}

JAGE_TEST(commands, a_placeholder_from_another_scope_is_dropped_with_an_error) {
    // number 0 of the main thread's scope must not resolve to the chunk call scope's own create
    for (const unsigned workers : {1u, 4u}) {
        jage::jobs::start(workers);
        e::World w;
        const e::Entity seed = w.create<DtValue>();
        e::Entity foreign = w.commands().create<DtOther>();
        e::Query q(w, e::QueryDesc{{e::type_id<DtValue>()}, {}, {}, {}, false});
        e::SystemDesc sys[] = {{"create-then-destroy-foreign", "test", &q, {}, [](e::World& wd, e::ChunkView&, void* u) {
            e::CommandBuffer& cb = wd.commands();
            const e::Entity mine = cb.create<DtTag>();
            cb.set(mine, DtValue{5});
            cb.destroy(*static_cast<const e::Entity*>(u));
        }, &foreign, {}}};
        e::run_systems(w, sys);
        const std::uint64_t errors = jage::core::diagnostic_counts().error;
        w.playback();
        JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);  // one Error for the dropped destroy
        // seed, the main thread's create and the system's create are all alive
        JAGE_CHECK(w.entity_count() == 3 && w.alive(seed));
        JAGE_CHECK(w.has<DtOther>(e::Entity{1, 1}) && w.has<DtTag>(e::Entity{2, 1}) && w.get_read<DtValue>(e::Entity{2, 1})->v == 5);
        jage::jobs::stop();
    }
    // inside one scope a placeholder resolves, after its scope closed it does not
    e::World w;
    w.command_barrier();
    e::Entity inner{};
    {
        const e::CommandScope scope(w, 1, 0);
        inner = w.commands().create<DtValue>();
        w.commands().set(inner, DtValue{3});
    }
    w.commands().add(inner, e::type_id<DtTag>());  // the main thread's loose scope: foreign
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    w.playback();
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
    JAGE_CHECK(w.entity_count() == 1 && w.get_read<DtValue>(e::Entity{0, 1})->v == 3 && !w.has<DtTag>(e::Entity{0, 1}));
}

JAGE_TEST(commands, job_workers_recording_outside_a_scope_are_an_error_on_every_playback) {
    // a worker job recording without a CommandScope still plays back, with an Error per playback
    jage::jobs::start(2);
    e::World w;
    for (int round = 0; round < 2; ++round) {
        w.command_barrier();
        std::atomic<bool> done{false};
        std::atomic<unsigned> worker{0};
        jage::jobs::Counter c;
        jage::jobs::run(jage::jobs::JobDesc{"loose", "test", [&] {
            worker.store(jage::jobs::current_worker());
            (void)w.commands().create<DtValue>();
            done.store(true);
        }, &c, nullptr});
        while (!done.load()) {}  // the main thread does not help: the second worker steals and runs the job
        jage::jobs::wait(c);
        JAGE_CHECK(worker.load() == 1);
        const std::uint64_t errors = jage::core::diagnostic_counts().error;
        w.playback();
        JAGE_CHECK(w.entity_count() == static_cast<std::size_t>(round + 1));
        JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
    }
    jage::jobs::stop();
}

JAGE_TEST(commands, create_with_types_places_once_and_set_with_buffers_owns_its_copy) {
    e::World w;
    const e::Entity ph = w.commands().create<DtValue, DtOther>();
    {
        DtBag bag;
        bag.items = {4, 5, 6};
        w.commands().set(ph, bag);  // the value with buffers is copied now: `bag` is gone at playback
    }
    w.playback();
    // one archetype per final component set, no intermediate {} or {DtValue} archetype
    JAGE_CHECK(w.archetype_count() == 2);
    const e::Entity created{0, 1};
    JAGE_CHECK(w.has<DtValue>(created) && w.has<DtOther>(created) && w.get_read<DtBag>(created)->items.size() == 3 && w.get_read<DtBag>(created)->items[2] == 6);
    // a buffer that is cleared without playback destroys its owned values (ASan checks the leak)
    w.commands().set(created, DtBag{});
    w.commands().clear();
    JAGE_CHECK(w.commands().empty());
}

JAGE_TEST(commands, systems_record_from_every_worker_without_a_race) {
    // chunk calls create, set, flag and destroy through their scope; same bits at 1 and all workers
    auto run = [](unsigned workers) {
        jage::jobs::start(workers);
        e::World w;
        for (int i = 0; i < 6000; ++i) { const e::Entity x = w.create<DtValue>(); w.get<DtValue>(x)->v = i; }
        e::Query q(w, e::QueryDesc{{e::type_id<DtValue>()}, {}, {}, {}, false});
        e::SystemDesc sys[] = {{"churn", "test", &q, {e::type_id<DtValue>()}, [](e::World& wd, e::ChunkView& v, void*) {
            auto val = v.get<DtValue>();
            const auto ents = v.entities();
            e::CommandBuffer& cb = wd.commands();
            for (std::uint32_t r = 0; r < v.count; ++r) {
                val[r].v += 1;
                if (val[r].v % 7 == 0) cb.destroy(ents[r]);
                else if (val[r].v % 5 == 0) { const e::Entity c = cb.create<DtValue, DtOther>(); cb.set(c, DtValue{val[r].v * 3}); }
                else if (val[r].v % 11 == 0) cb.add(ents[r], e::type_id<DtTag>());
            }
        }, nullptr, {}}};
        for (int step = 0; step < 20; ++step) { w.advance_tick(); e::run_systems(w, sys); w.playback(); }
        const std::uint64_t h = e::world_hash(w);
        jage::jobs::stop();
        return h;
    };
    const std::uint64_t one = run(1);
    JAGE_CHECK(run(0) == one);
    JAGE_CHECK(run(4) == one);
}

JAGE_TEST(systems, writers_of_one_mapped_chunk_and_declared_reads) {
    // two systems write different columns of mapped chunks; run_systems copies them first (TSan)
    e::World src;
    for (int i = 0; i < 3000; ++i) { const e::Entity x = src.create<DtValue, DtOther>(); src.get<DtValue>(x)->v = i; }
    const std::vector<std::uint8_t> bytes = e::bake(src);
    jage::jobs::start();
    e::World w;
    JAGE_CHECK(e::load_baked(w, bytes));
    e::Query qv(w, e::QueryDesc{{e::type_id<DtValue>()}, {}, {}, {}, false});
    e::Query qo(w, e::QueryDesc{{e::type_id<DtOther>()}, {}, {}, {}, false});
    e::Query qt(w, e::QueryDesc{{e::type_id<DtTag>()}, {}, {}, {}, false});
    const e::Entity reader = w.create<DtTag>();
    std::atomic<std::int64_t> seen{-1};
    e::SystemDesc sys[] = {
        {"values", "test", &qv, {e::type_id<DtValue>()}, [](e::World&, e::ChunkView& v, void*) { for (DtValue& x : v.get<DtValue>()) x.v += 1000000; }, nullptr, {}},
        {"others", "test", &qo, {e::type_id<DtOther>()}, [](e::World&, e::ChunkView& v, void*) { for (DtOther& x : v.get<DtOther>()) x.v = 1; }, nullptr, {}},
        // a declared read of another entity's DtValue orders this system after DtValue's writer
        {"reader", "test", &qt, {}, [](e::World& wd, e::ChunkView&, void* u) {
            const DtValue* first = wd.get_read<DtValue>(e::Entity{0, 1});
            static_cast<std::atomic<std::int64_t>*>(u)->store(first != nullptr ? first->v : -2);
        }, &seen, {e::type_id<DtValue>()}},
    };
    e::run_systems(w, sys);
    JAGE_CHECK(seen.load() == 1000000);
    JAGE_CHECK(w.get_read<DtOther>(e::Entity{0, 1})->v == 1 && w.get_read<DtValue>(e::Entity{2999, 1})->v == 1002999 && w.alive(reader));
    jage::jobs::stop();
}


JAGE_TEST(hash, equal_states_equal_hashes_and_parts_name_the_difference) {
    auto build = [] {
        auto w = std::make_unique<e::World>();
        for (int i = 0; i < 1500; ++i) { const e::Entity x = w->create<DtValue>(); w->get<DtValue>(x)->v = i; }
        const e::Entity root = w->create();
        const e::Entity child = w->create();
        (void)e::set_parent(*w, child, root);  // Parent has 4 bytes of padding, Children a buffer
        return w;
    };
    auto a = build();
    auto b = build();
    JAGE_CHECK(a->id() != b->id());  // process identities differ, the hash does not
    const e::WorldHash ha = e::hash_world(*a);
    JAGE_CHECK(ha.value == e::world_hash(*b) && ha.value != 0);
    JAGE_CHECK(part(ha, "tick") && part(ha, "entities") && part(ha, "layout") && part(ha, "DtValue") && part(ha, "Parent") && part(ha, "Children") && part(ha, "commands"));
    // padding bytes never count: scribble over the Parent padding of one world
    e::Query pq(*b, e::QueryDesc{{e::type_id<e::Parent>()}, {}, {}, {}, true});
    pq.each_chunk([](e::ChunkView& v) { auto* p = reinterpret_cast<unsigned char*>(v.get<e::Parent>().data()); std::memset(p + 12, 0xAB, 4); });
    JAGE_CHECK(e::world_hash(*b) == ha.value);
    auto differs_in = [&](e::World& w, std::string_view name) {
        const e::WorldHash h = e::hash_world(w);
        std::vector<std::string_view> changed;
        for (std::size_t i = 0; i < h.parts.size(); ++i) if (i >= ha.parts.size() || h.parts[i].hash != ha.parts[i].hash) changed.push_back(h.parts[i].name);
        return h.value != ha.value && changed.size() == 1 && changed[0] == name;
    };
    {
        auto w = build();
        e::Query q(*w, e::QueryDesc{{e::type_id<DtValue>()}, {}, {}, {}, true});
        q.each_chunk([](e::ChunkView& v) { if (v.chunk_index == 0) v.get<DtValue>()[3].v = 42; });
        JAGE_CHECK(differs_in(*w, "DtValue"));
    }
    {
        auto w = build();
        w->advance_tick();
        JAGE_CHECK(differs_in(*w, "tick"));
    }
    {
        auto w = build();
        w->set_enabled(e::Entity{7, 1}, false);  // an enable bit and the chunk's enabled version (stamped with the same tick)
        JAGE_CHECK(differs_in(*w, "layout"));
    }
    {
        auto w = build();
        (void)w->commands().create<DtValue>();
        JAGE_CHECK(differs_in(*w, "commands"));
        w->playback();
        JAGE_CHECK(e::world_hash(*w) != ha.value);  // one more entity now
    }
    {
        // the free list order decides future ids: it is part of the entity table
        auto x = build();
        auto y = build();
        x->destroy(e::Entity{3, 1}); x->destroy(e::Entity{4, 1});
        y->destroy(e::Entity{4, 1}); y->destroy(e::Entity{3, 1});
        const e::WorldHash hx = e::hash_world(*x), hy = e::hash_world(*y);
        JAGE_CHECK(hx.value != hy.value && part(hx, "entities")->hash != part(hy, "entities")->hash);
    }
}


namespace {

// Breaks the contract on purpose: system "leak" writes the pool size, "pid" the process id.
class Leaky final : public e::ScenarioRun {
public:
    Leaky(e::World& w, std::size_t n, bool pid)
        : q_(w, e::QueryDesc{{e::type_id<DtValue>()}, {}, {}, {}, false}), qo_(w, e::QueryDesc{{e::type_id<DtOther>()}, {}, {}, {}, false}) {
        sys_.push_back(e::SystemDesc{"count", "test", &q_, {e::type_id<DtValue>()}, [](e::World&, e::ChunkView& v, void*) { for (DtValue& x : v.get<DtValue>()) x.v += 1; }, &step_, {}});
        if (pid) sys_.push_back(e::SystemDesc{"pid", "test", &qo_, {e::type_id<DtOther>()}, [](e::World&, e::ChunkView& v, void* u) {
            if (*static_cast<std::uint64_t*>(u) >= 5) for (DtOther& x : v.get<DtOther>()) x.v = jage::platform::current_process_id();
        }, &step_, {}});
        else sys_.push_back(e::SystemDesc{"leak", "test", &q_, {e::type_id<DtValue>()}, [](e::World&, e::ChunkView& v, void* u) {
            if (*static_cast<std::uint64_t*>(u) >= 3) for (DtValue& x : v.get<DtValue>()) x.v = jage::jobs::worker_count();
        }, &step_, {}});
        for (std::size_t i = 0; i < n; ++i) (void)w.create<DtValue, DtOther>();
    }
    void before_step(e::World&, std::uint64_t step) override { step_ = step; }
    std::span<e::SystemDesc> systems() override { return sys_; }
private:
    e::Query q_, qo_;
    std::vector<e::SystemDesc> sys_;
    std::uint64_t step_ = 0;
};

const e::ScenarioRegistration leak_scenario{e::Scenario{"test-leak", "test: a system writes the worker count from step 3", [](e::World& w, std::uint64_t, std::size_t n) -> std::unique_ptr<e::ScenarioRun> { return std::make_unique<Leaky>(w, n, false); }}};
const e::ScenarioRegistration pid_scenario{e::Scenario{"test-pid", "test: a system writes the process id from step 5", [](e::World& w, std::uint64_t, std::size_t n) -> std::unique_ptr<e::ScenarioRun> { return std::make_unique<Leaky>(w, n, true); }}};

std::vector<std::string> second_process() { return {jage::platform::executable_path(), "world"}; }

}  // namespace

JAGE_TEST(determinism, harness_names_the_first_diverging_step_system_and_component) {
    e::DeterminismOptions o;
    o.scenario.entities = 2000;
    o.scenario.steps = 10;
    o.workers = {1, 2};
    const e::DeterminismReport r = e::check_determinism(*e::find_scenario("test-leak"), o);
    JAGE_CHECK(!r.identical && r.error.empty());
    JAGE_CHECK(r.reference == "1 worker" && r.diverging == "2 workers");
    JAGE_CHECK(r.step == 3 && r.system == "leak" && r.component == "DtValue");
    // across processes: the in-process runs agree, the second process differs from step 5 in "pid"
    o.workers = {2};
    o.second_process = second_process();
    const e::DeterminismReport p = e::check_determinism(*e::find_scenario("test-pid"), o);
    JAGE_CHECK(!p.identical && p.error.empty());
    JAGE_CHECK(p.diverging.starts_with("second process") && p.step == 5 && p.system == "pid" && p.component == "DtOther");
}

// a second process with "\r" line ends is an error that shows it; the reference hash is kept
JAGE_TEST(determinism, a_second_process_with_carriage_returns_is_an_error_that_shows_them) {
    e::DeterminismOptions o;
    o.scenario.entities = 200;
    o.scenario.steps = 5;
    o.workers = {1};
    o.inline_run = false;
    const e::DeterminismReport clean = e::check_determinism(*e::find_scenario("ecs-churn"), o);
    JAGE_CHECK(clean.identical && clean.final_hash != 0);
    o.second_process = {jage::platform::executable_path(), "crlf-world"};
    const e::DeterminismReport r = e::check_determinism(*e::find_scenario("ecs-churn"), o);
    JAGE_CHECK(!r.identical && r.error == "the second process printed no worker count: \"workers 4\\r\"");
    JAGE_CHECK(r.final_hash == clean.final_hash);
}

// `jage world hash --execution` gives the same hash inline, on the pool and in Auto.
JAGE_TEST(determinism, world_command_execution_modes_hash_the_same) {
    const std::string exe = jage::platform::executable_path();
    std::string reference;
    for (const std::string_view x : {"auto", "inline", "parallel"}) {
        const std::string_view args[] = {"world", "hash", "--scenario", "ecs-churn", "--entities", "500", "--steps", "40", "--workers", "4", "--execution", x};
        jage::platform::ProcessResult out;
        JAGE_CHECK(jage::test::run_process(exe, args, out));
        const std::string first = out.stdout_text.substr(0, out.stdout_text.find('\n'));
        JAGE_CHECK(first.starts_with("world-hash 0x"));
        if (reference.empty()) reference = first;
        JAGE_CHECK(first == reference);
    }
    const std::string_view refused[] = {"world", "determinism", "--steps", "5", "--execution", "inline"};
    jage::platform::ProcessResult out;
    JAGE_CHECK(jage::test::run_process(exe, refused, out, 2));
    const std::string_view bad[] = {"world", "hash", "--scenario", "ecs-churn", "--execution", "fast"};
    JAGE_CHECK(jage::test::run_process(exe, bad, out, 2));
}

JAGE_TEST(determinism, churn_hash_sequences_match_for_every_worker_count_and_two_processes) {
    // the acceptance run of 10 000 steps where no sanitizer builds, 2 000 steps under one
    const bool full = !jage::test::sanitized();
    e::DeterminismOptions o;
    o.scenario.seed = 1;
    o.scenario.entities = 2000;
    o.scenario.steps = full ? 10000 : 2000;
    if (full) o.workers = {1, 2, 4, 8, 0};
    else o.workers = {1, 4, 0};
    o.second_process = second_process();
    const auto t0 = jage::platform::monotonic_ns();
    const e::DeterminismReport r = e::check_determinism(*e::find_scenario("ecs-churn"), o);
    const auto t1 = jage::platform::monotonic_ns();
    for (const std::string& label : r.runs) std::printf("    run: %s\n", label.c_str());
    std::printf("    %s after %llu steps (%.1f s)%s%s\n", r.identical ? "identical" : "DIVERGED", static_cast<unsigned long long>(o.scenario.steps), static_cast<double>(t1 - t0) / 1e9,
                r.error.empty() ? "" : ": ", r.error.c_str());
    if (!r.identical && r.error.empty()) std::printf("    first difference: %s vs %s at step %llu after %s in %s\n", r.reference.c_str(), r.diverging.c_str(), static_cast<unsigned long long>(r.step), r.system.c_str(), r.component.c_str());
    const std::size_t count = full ? 7 : 5;
    JAGE_CHECK(r.error.empty() && r.identical && r.runs.size() == count && r.runs[count - 2].starts_with("inline, ") && r.runs[count - 1].starts_with("second process, "));
    // the 10 000-step value is the same on arm64 macOS, x86-64 Linux and Windows; the 2 000-step value is measured on arm64 macOS
    const std::uint64_t pin = full ? 0xd84801d965741e7aULL : 0x9cf184dd86e41544ULL;
    std::printf("    final hash %s (pinned %s)\n", e::hash_text(r.final_hash).c_str(), e::hash_text(pin).c_str());
    JAGE_CHECK(r.final_hash == pin);
}
