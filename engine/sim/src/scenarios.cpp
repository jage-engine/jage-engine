// Time-domain scenarios: the registry, the built-in `multirate` and the ECS determinism adapter.
#include <algorithm>
#include <atomic>
#include <limits>

#include "jage/core/bench.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/sim/sim.hpp"

// Simulation code: no fused multiply-adds (manual chapter 02 "Floating point"; the target has the policy too).
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

// The multirate scenario's components: internal fixtures, left out of docs, the C# surface and the inspector.
struct MultirateBody {
    double px = 0, py = 0, vx = 0, vy = 0;
};
JAGE_COMPONENT(MultirateBody, 1) {
    b.internal();
    JAGE_FIELD(px).doc("multirate scenario: position x in metres");
    JAGE_FIELD(py).doc("multirate scenario: position y in metres");
    JAGE_FIELD(vx).doc("multirate scenario: velocity x in metres per second");
    JAGE_FIELD(vy).doc("multirate scenario: velocity y in metres per second");
}
struct MultirateDrive {
    double fx = 0, fy = 0;
};
JAGE_COMPONENT(MultirateDrive, 1) { b.internal(); JAGE_FIELD(fx).doc("multirate scenario: control force x"); JAGE_FIELD(fy).doc("multirate scenario: control force y"); }
struct MultirateReading {
    double px = 0, py = 0;
    std::uint64_t samples = 0;
};
JAGE_COMPONENT(MultirateReading, 1) {
    b.internal();
    JAGE_FIELD(px).doc("multirate scenario: sensed position x");
    JAGE_FIELD(py).doc("multirate scenario: sensed position y");
    JAGE_FIELD(samples).doc("multirate scenario: sensor runs that saw this entity");
}
struct MultirateAge {
    std::uint32_t seconds = 0;
    std::uint32_t lifespan = 0;
};
JAGE_COMPONENT(MultirateAge, 1) { b.internal(); JAGE_FIELD(seconds).doc("multirate scenario: census runs survived"); JAGE_FIELD(lifespan).doc("multirate scenario: census runs until replaced"); }
struct MultirateLedger {
    std::int64_t utc_ns = 0;
    std::uint64_t updates = 0;
    double energy = 0;
};
JAGE_COMPONENT(MultirateLedger, 1) {
    b.internal();
    JAGE_FIELD(utc_ns).doc("multirate scenario: simulated UTC of the last ledger run");
    JAGE_FIELD(updates).doc("multirate scenario: ledger runs");
    JAGE_FIELD(energy).doc("multirate scenario: kinetic energy sum at the last ledger run");
}

namespace jage::sim {
namespace {

std::vector<Scenario>& registry() {
    static std::vector<Scenario> r;
    return r;
}

using ecs::type_id;

class Multirate final : public ScenarioData {
public:
    explicit Multirate(ecs::World& w)
        : drive_q(w, ecs::QueryDesc{{type_id<MultirateBody>(), type_id<MultirateDrive>()}, {}, {}, {}, false}),
          body_q(w, ecs::QueryDesc{{type_id<MultirateBody>()}, {}, {}, {}, false}),
          sensor_q(w, ecs::QueryDesc{{type_id<MultirateBody>(), type_id<MultirateReading>()}, {}, {}, {}, false}),
          census_q(w, ecs::QueryDesc{{type_id<MultirateBody>(), type_id<MultirateAge>()}, {}, {}, {}, false}), world_(&w) {}
    ecs::Query drive_q, body_q, sensor_q, census_q;
    bool can_reseed() const noexcept override { return true; }
    bool reseed(std::uint64_t value, std::string&) override {
        seed = value;
        return true;
    }
    ecs::Entity ledger{};
    double gust = 0.2;   // standard deviation per 50 Hz cycle, m/s^2
    double drag = 0.05;  // parameter: linear drag per second
    // the ledger's figures and the body count: the outcome of a multirate run
    void outcome(core::json::Object& out) const override {
        const MultirateLedger* l = world_->get_read<MultirateLedger>(ledger);
        out.emplace_back("bodies", core::json::Value(static_cast<std::int64_t>(world_->entity_count() - 1)));
        out.emplace_back("ledger_updates", core::json::Value(static_cast<std::int64_t>(l != nullptr ? l->updates : 0)));
        out.emplace_back("kinetic_energy", core::json::Value(l != nullptr ? l->energy : 0.0));
    }
    const ecs::World* world_ = nullptr;
};

void spawn(std::uint64_t seed, std::uint64_t key, std::uint64_t index, MultirateBody& body, MultirateAge& age) {
    core::Rng r = core::Rng::stream(seed, "multirate.spawn", key, index);
    body = MultirateBody{r.uniform(-10.0, 10.0), r.uniform(-10.0, 10.0), r.uniform(-1.0, 1.0), r.uniform(-1.0, 1.0)};
    age = MultirateAge{0, static_cast<std::uint32_t>(r.range(5, 60))};
}

// 10 Hz: a proportional-derivative controller towards the origin with noise from the entity's control stream
void sys_control(ecs::World&, ecs::ChunkView& v, const Tick& t, void* user) {
    const auto& s = *static_cast<const Multirate*>(user);
    const auto body = v.get_read<MultirateBody>();
    auto drive = v.get<MultirateDrive>();
    const auto ents = v.entities();
    for (std::uint32_t i = 0; i < v.count; ++i) {
        core::Rng r = core::Rng::stream(s.seed, "multirate.control", ents[i].id(), t.cycle);
        drive[i].fx = -0.8 * body[i].px - 0.3 * body[i].vx + 0.5 * r.normal();
        drive[i].fy = -0.8 * body[i].py - 0.3 * body[i].vy + 0.5 * r.normal();
    }
}

// 50 Hz: one gust for everyone from the wind stream of the cycle
void sys_wind(ecs::World&, ecs::ChunkView& v, const Tick& t, void* user) {
    const auto& s = *static_cast<const Multirate*>(user);
    core::Rng r = core::Rng::stream(s.seed, "multirate.wind", 0, t.cycle);
    const double gx = r.normal(0.0, s.gust), gy = r.normal(0.0, s.gust);
    auto body = v.get<MultirateBody>();
    for (MultirateBody& b : body) {
        b.vx += gx * t.dt;
        b.vy += gy * t.dt;
    }
}

// 100 Hz: semi-implicit Euler with drag
void sys_physics(ecs::World&, ecs::ChunkView& v, const Tick& t, void* user) {
    const double drag = static_cast<const Multirate*>(user)->drag;
    auto body = v.get<MultirateBody>();
    const auto drive = v.get_read<MultirateDrive>();
    for (std::uint32_t i = 0; i < v.count; ++i) {
        MultirateBody& b = body[i];
        b.vx += (drive[i].fx - drag * b.vx) * t.dt;
        b.vy += (drive[i].fy - drag * b.vy) * t.dt;
        b.px += b.vx * t.dt;
        b.py += b.vy * t.dt;
    }
}

// 20 Hz, late simulation: a position sensor with noise from the entity's sensor stream
void sys_sensor(ecs::World&, ecs::ChunkView& v, const Tick& t, void* user) {
    const auto& s = *static_cast<const Multirate*>(user);
    const auto body = v.get_read<MultirateBody>();
    auto reading = v.get<MultirateReading>();
    const auto ents = v.entities();
    for (std::uint32_t i = 0; i < v.count; ++i) {
        core::Rng r = core::Rng::stream(s.seed, "multirate.sensor", ents[i].id(), t.cycle);
        reading[i].px = body[i].px + r.normal(0.0, 0.01);
        reading[i].py = body[i].py + r.normal(0.0, 0.01);
        ++reading[i].samples;
    }
}

// 1 Hz, late simulation: ages every body and replaces the ones at the end of their lifespan through the command buffer
void sys_census(ecs::World& w, ecs::ChunkView& v, const Tick& t, void* user) {
    const auto& s = *static_cast<const Multirate*>(user);
    auto age = v.get<MultirateAge>();
    const auto ents = v.entities();
    ecs::CommandBuffer& cb = w.commands();
    for (std::uint32_t i = 0; i < v.count; ++i) {
        if (++age[i].seconds < age[i].lifespan) continue;
        cb.destroy(ents[i]);
        const ecs::Entity e = cb.create<MultirateBody, MultirateDrive, MultirateReading, MultirateAge>();
        MultirateBody b;
        MultirateAge a;
        spawn(s.seed, ents[i].id(), t.cycle, b, a);
        cb.set(e, b);
        cb.set(e, a);
    }
}

// 10 Hz, late simulation, main thread: the ledger records the simulated time and the kinetic energy
void sys_ledger(ecs::World& w, const Tick& t, void* user) {
    auto& s = *static_cast<Multirate*>(user);
    double energy = 0;
    s.body_q.each_chunk([&](ecs::ChunkView& v) {
        for (const MultirateBody& b : v.get_read<MultirateBody>()) energy += 0.5 * (b.vx * b.vx + b.vy * b.vy);
    });
    // an external input may have destroyed the ledger or removed its component
    MultirateLedger* l = w.get<MultirateLedger>(s.ledger);
    if (l == nullptr) return;
    l->utc_ns = t.utc_ns;
    ++l->updates;
    l->energy = energy;
}

// A parameter of a set: a finite number at least `min`; false with the reason otherwise.
bool number_param(const core::json::Value& v, std::string_view name, double min, double& out, std::string& error) {
    const double x = v.as_double();
    if (!v.is_number() || !(x >= min) || x > 1e300) {
        error = "parameter " + std::string(name) + " must be a finite number of at least " + std::to_string(min);
        return false;
    }
    out = x;
    return true;
}

JAGE_SYSTEM("control", "multirate") {
    s.internal();
    s.group(Group::Simulation).hz(10).reads<MultirateBody>().writes<MultirateDrive>().doc("multirate scenario: a proportional-derivative controller towards the origin with control-stream noise");
}
JAGE_SYSTEM("wind", "multirate") {
    s.internal();
    s.group(Group::Simulation).hz(50).order(1).reads<MultirateBody>().writes<MultirateBody>().doc("multirate scenario: one gust for every body from the wind stream of the cycle");
}
JAGE_SYSTEM("physics", "multirate") {
    s.internal();
    s.group(Group::Simulation).hz(100).order(2).reads<MultirateBody, MultirateDrive>().writes<MultirateBody>().doc("multirate scenario: semi-implicit Euler with drag");
}
JAGE_SYSTEM("sensor", "multirate") {
    s.internal();
    s.group(Group::LateSimulation).hz(20).phase(4).reads<MultirateBody, MultirateReading>().writes<MultirateReading>().doc("multirate scenario: a position sensor with noise from the entity's sensor stream");
}
JAGE_SYSTEM("census", "multirate") {
    s.internal();
    s.group(Group::LateSimulation).hz(1).phase(99).order(1).reads<MultirateAge>().writes<MultirateAge>().doc("multirate scenario: ages every body and replaces the spent ones through the command buffer");
}
JAGE_SYSTEM("ledger", "multirate") {
    s.internal();
    s.group(Group::LateSimulation).hz(10).phase(9).order(2).reads<MultirateBody>().writes<MultirateLedger>().doc("multirate scenario, main thread: records the simulated time and the kinetic energy");
}
JAGE_SYSTEM("before-step", "sim") {
    s.internal();
    s.order(std::numeric_limits<std::int32_t>::min()).doc("runs the before_step hook of an ECS scenario");
}

std::unique_ptr<ScenarioData> create_multirate_with(Simulation& sim, ecs::World& w, std::uint64_t seed, std::size_t entities, const core::json::Value& params,
                                                    std::string& error) {
    auto s = std::make_unique<Multirate>(w);
    s->seed = seed;
    if (params.type() == core::json::Type::Object) {
        for (const auto& [key, value] : params.as_object()) {
            if (key == "gust") { if (!number_param(value, key, 0.0, s->gust, error)) return nullptr; }
            else if (key == "drag") { if (!number_param(value, key, 0.0, s->drag, error)) return nullptr; }
            else { error = "multirate has no parameter " + key + " (gust, drag)"; return nullptr; }
        }
    } else if (!params.is_null()) {
        error = "multirate: the parameter set must be an object";
        return nullptr;
    }
    s->ledger = w.create<MultirateLedger>();
    for (std::size_t i = 0; i < entities; ++i) {
        const ecs::Entity e = w.create<MultirateBody, MultirateDrive, MultirateReading, MultirateAge>();
        spawn(seed, i, 0xFFFFFFFFFFFFFFFFULL, *w.get<MultirateBody>(e), *w.get<MultirateAge>(e));
    }
    Multirate* d = s.get();
    const auto bind = [d](std::string_view name, ecs::Query* query, decltype(System::each) each, decltype(System::main) main) {
        System sys = declared(name);
        sys.query = query;
        sys.each = each;
        sys.main = main;
        sys.user = d;
        return sys;
    };
    const System systems[] = {
        bind("control", &d->drive_q, &sys_control, nullptr),
        bind("wind", &d->body_q, &sys_wind, nullptr),
        bind("physics", &d->drive_q, &sys_physics, nullptr),
        bind("sensor", &d->sensor_q, &sys_sensor, nullptr),
        bind("census", &d->census_q, &sys_census, nullptr),
        bind("ledger", nullptr, nullptr, &sys_ledger),
    };
    for (const System& sys : systems)
        if (sim.add(sys, &error) == kNoSystem) { error = "multirate needs a base rate that 1, 10, 20, 50 and 100 Hz divide (100 Hz): " + error; return nullptr; }
    return s;
}

std::unique_ptr<ScenarioData> create_multirate(Simulation& sim, ecs::World& w, std::uint64_t seed, std::size_t entities, std::string& error) {
    return create_multirate_with(sim, w, seed, entities, core::json::Value(), error);
}

class LodPatrol final : public ScenarioData {
public:
    static ecs::QueryDesc agents() {
        ecs::QueryDesc d;
        d.all = {type_id<MultirateBody>(), type_id<MultirateReading>()};
        d.shared_types = {type_id<SimulationLod>()};
        return d;
    }

    explicit LodPatrol(ecs::World& world) : query(world, agents()) {}
    mutable ecs::Query query;

    void outcome(core::json::Object& out) const override {
        std::uint64_t updates = 0, sleeping = 0;
        for (const ecs::ChunkView& v : query.chunks()) {
            if (SimulationLod::unpack(v.shared_value(type_id<SimulationLod>())).period == 0) sleeping += v.count;
            for (const auto& reading : v.get_read<MultirateReading>()) updates += reading.samples;
        }
        out.emplace_back("updates", core::json::Value(updates));
        out.emplace_back("sleeping", core::json::Value(sleeping));
    }

    static void patrol(ecs::World&, ecs::ChunkView& v, const Tick& t, void*) {
        auto body = v.get<MultirateBody>();
        auto reading = v.get<MultirateReading>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            auto& b = body[i];
            if ((b.px > 10 && b.vx > 0) || (b.px < -10 && b.vx < 0)) b.vx = -b.vx;
            if ((b.py > 10 && b.vy > 0) || (b.py < -10 && b.vy < 0)) b.vy = -b.vy;
            b.px += b.vx * t.dt;
            b.py += b.vy * t.dt;
            reading[i] = MultirateReading{b.px, b.py, reading[i].samples + 1};
        }
    }
};

std::unique_ptr<ScenarioData> create_lod_with(Simulation& sim, ecs::World& w, std::uint64_t seed, std::size_t entities, const core::json::Value& params,
                                               std::string& error) {
    std::vector<std::uint32_t> periods{1, 3, 10, 0};
    if (!params.is_null()) {
        if (params.type() != core::json::Type::Object) { error = "simulation-lod requires a parameter object"; return nullptr; }
        for (const auto& [key, values] : params.as_object()) {
            if (key != "periods" || values.type() != core::json::Type::Array || values.as_array().empty() || values.as_array().size() > 16) {
                error = "simulation-lod takes periods, an array of 1 to 16 tick intervals";
                return nullptr;
            }
            periods.clear();
            for (const auto& n : values.as_array()) {
                if (n.type() != core::json::Type::Int || n.as_int() < 0 || n.as_int() > 120) {
                    error = "simulation-lod periods must be integers from 0 to 120";
                    return nullptr;
                }
                periods.push_back(static_cast<std::uint32_t>(n.as_int()));
            }
        }
    }
    auto data = std::make_unique<LodPatrol>(w);
    for (std::size_t i = 0; i < entities; ++i) {
        const auto period = periods[i % periods.size()];
        const auto phase = period == 0 ? 0u : static_cast<std::uint32_t>((i / periods.size()) % period);
        const auto e = w.create<MultirateBody, MultirateReading>();
        w.set_shared(e, SimulationLod{period, phase}.shared());
        core::Rng rng = core::Rng::stream(seed, "simulation-lod", i, 0);
        *w.get<MultirateBody>(e) = MultirateBody{rng.uniform(-10.0, 10.0), rng.uniform(-10.0, 10.0), rng.uniform(-1.0, 1.0), rng.uniform(-1.0, 1.0)};
    }
    System sys;
    sys.name = "sim.lod.patrol";
    sys.query = &data->query;
    sys.writes = data->query.desc().all;
    sys.each = &LodPatrol::patrol;
    if (sim.add(std::move(sys), &error) == kNoSystem) return nullptr;
    return data;
}

std::unique_ptr<ScenarioData> create_lod(Simulation& sim, ecs::World& w, std::uint64_t seed, std::size_t entities, std::string& error) {
    return create_lod_with(sim, w, seed, entities, {}, error);
}

constexpr core::BenchParameter kPatrolParameters[] = {
    {"agents", "100000", "number of patrol agents split across periods 1, 3, 10 and 0"},
    {"workers", "4", "job workers for the patrol phase"},
};

core::BenchOutcome bench_patrol(core::BenchSession& session, const void*, std::string& error) {
    std::int64_t agents = 0, workers = 0;
    if (!session.integer("agents", 1, 1'000'000, agents, error) || !session.integer("workers", 1, 256, workers, error))
        return core::BenchOutcome::BadInput;
    const jobs::ScopedStart pool(static_cast<unsigned>(workers));
    session.backend("none", "", false, core::BenchSession::Surface::None);
    session.fixed_hz(30);
    ecs::World world;
    Simulation sim(world, 30, 0);
    auto data = create_lod(sim, world, 42, static_cast<std::size_t>(agents), error);
    if (!data) return core::BenchOutcome::Failed;
    session.loaded();
    std::uint64_t measured_updates = 0;
    while (session.begin_step()) {
        const auto ran = sim.run(1);
        session.end_step();
        if (ran != 1) {
            error = "patrol simulation stopped before the requested step";
            return core::BenchOutcome::Failed;
        }
        const auto systems = sim.systems();
        const auto& patrol = systems.front();
        session.counter("updated_rows", static_cast<std::int64_t>(patrol.selected_rows));
        session.counter("skipped_rows", static_cast<std::int64_t>(patrol.skipped_rows));
        if (sim.step() > session.setup().warmup) measured_updates += patrol.selected_rows;
    }
    const auto mem = ecs::memory_use(world);
    session.memory_part("owned_chunks", mem.owned_chunk_bytes);
    session.memory_part("tables", mem.table_bytes);
    session.result("world_hash", ecs::hash_text(ecs::world_hash(world)));
    session.result("updates", std::to_string(measured_updates));
    session.fact("workers", core::json::Value(static_cast<std::int64_t>(jobs::worker_count())));
    session.fact("sleeping", core::json::Value(agents / 4));
    return core::BenchOutcome::Ran;
}

// An ECS determinism scenario on the clock: its before_step first, its systems as one phase on every base step.
class EcsScenario final : public ScenarioData {
public:
    std::unique_ptr<ecs::ScenarioRun> run;
    static void before(ecs::World& w, const Tick& t, void* user) { static_cast<ecs::ScenarioRun*>(user)->before_step(w, t.step); }
    static void each(ecs::World& w, ecs::ChunkView& v, const Tick&, void* user) {
        const auto& d = *static_cast<const ecs::SystemDesc*>(user);
        d.fn(w, v, d.user);
    }
};

struct EntryState {
    std::uint64_t rows = 0, steps = 0;
    std::atomic<std::uint64_t> written{0}, read{0}, early{0};
};
void entry_writer(ecs::World&, ecs::ChunkView& v, const Tick&, void* user) {
    auto& s = *static_cast<EntryState*>(user);
    const std::span<MultirateAge> age = v.get<MultirateAge>();
    jobs::Counter done;
    jobs::parallel_for(jobs::ParallelForDesc{"entry-writer", "sim", v.count, 1, [&s, age](std::size_t b, std::size_t e) {
        for (std::size_t i = b; i < e; ++i) age[i].seconds = static_cast<std::uint32_t>(s.steps + 1);
        s.written.fetch_add(e - b);
    }, &done});
    jobs::wait(done);
}
void entry_reader(ecs::World&, ecs::ChunkView& v, const Tick&, void* user) {
    auto& s = *static_cast<EntryState*>(user);
    if (s.written.load() != s.rows * (s.steps + 1)) s.early.fetch_add(1);
    const std::span<const MultirateAge> age = v.get_read<MultirateAge>();
    const std::span<MultirateReading> reading = v.get<MultirateReading>();
    for (std::size_t i = 0; i < v.count; ++i)
        if (age[i].seconds == s.steps + 1) ++reading[i].samples;
    s.read.fetch_add(v.count);
}
void entry_main(ecs::World&, const Tick&, void* user) {
    auto& s = *static_cast<EntryState*>(user);
    if (s.read.load() != s.rows * (s.steps + 1)) s.early.fetch_add(1);
    ++s.steps;
}

// test-scene probe: on 1 and 8 workers in every phase execution, a system finds the work its declarations order before it done at entry
bool probe_dependency_at_entry() {
    const bool was = jobs::started();
    const unsigned previous = jobs::worker_count();
    bool ok = true;
    for (const unsigned workers : {1u, 8u}) {
        if (jobs::started()) jobs::stop();
        jobs::start(workers);
        for (const ecs::PhaseExecution mode : {ecs::PhaseExecution::Inline, ecs::PhaseExecution::Parallel, ecs::PhaseExecution::Auto}) {
            ecs::World w;
            w.set_phase_execution(mode);
            Simulation sim(w, 100);
            EntryState state;
            state.rows = 3000;
            for (std::uint64_t i = 0; i < state.rows; ++i) (void)w.create<MultirateAge, MultirateReading>();
            ecs::QueryDesc writes_q, reads_q;
            writes_q.all = {ecs::type_id<MultirateAge>()};
            reads_q.all = {ecs::type_id<MultirateAge>(), ecs::type_id<MultirateReading>()};
            ecs::Query writer_q(w, std::move(writes_q)), reader_q(w, std::move(reads_q));
            System writer;
            writer.name = "entry-writer";
            writer.query = &writer_q;
            writer.writes = {ecs::type_id<MultirateAge>()};
            writer.each = &entry_writer;
            writer.user = &state;
            System reader;
            reader.name = "entry-reader";
            reader.order = 1;
            reader.query = &reader_q;
            reader.writes = {ecs::type_id<MultirateReading>()};
            reader.each = &entry_reader;
            reader.user = &state;
            System main;
            main.name = "entry-main";
            main.order = 2;
            main.reads = {ecs::type_id<MultirateReading>()};
            main.main = &entry_main;
            main.user = &state;
            ok = ok && sim.add(writer) != kNoSystem && sim.add(reader) != kNoSystem && sim.add(main) != kNoSystem;
            (void)sim.run(20);
            std::uint64_t samples = 0;
            for (ecs::ChunkView& v : reader_q.chunks())
                for (const MultirateReading& r : v.get_read<MultirateReading>()) samples += r.samples;
            ok = ok && state.steps == 20 && state.early.load() == 0 && samples == state.rows * 20;
        }
        jobs::stop();
    }
    if (was) jobs::start(previous);
    return ok;
}

// test-scene probe: 300 steps of multirate give the same world hash run headless and through real-time frames at 60 fps
bool probe_frame_rates() {
    std::uint64_t hashes[2] = {0, 0};
    for (int mode = 0; mode < 2; ++mode) {
        ecs::World w;
        Simulation sim(w, 100);
        std::string error;
        const std::unique_ptr<ScenarioData> data = create_scenario("multirate", sim, w, 7, 200, error);
        if (data == nullptr) return false;
        if (mode == 0) (void)sim.run(300);
        else {
            sim.stop_at(300);
            while (!sim.paused()) (void)sim.frame(16'666'667);
        }
        if (sim.step() != 300) return false;
        hashes[mode] = ecs::world_hash(w);
    }
    return hashes[0] == hashes[1];
}

}  // namespace

ScenarioRegistration::ScenarioRegistration(const Scenario& s) noexcept {
    auto& r = registry();
    r.push_back(s);
    std::sort(r.begin(), r.end(), [](const Scenario& a, const Scenario& b) { return a.name < b.name; });
}

std::span<const Scenario> scenarios() noexcept { return registry(); }

std::uint32_t scenario_base_hz(std::string_view name) noexcept {
    for (const Scenario& s : registry()) if (s.name == name) return s.base_hz;
    return kDefaultBaseHz;
}

bool ScenarioData::load_state(std::span<const std::uint8_t> bytes, std::string& error) {
    if (bytes.empty()) return true;
    error = "scenario " + scenario + " holds no state outside the world, but the snapshot carries " + std::to_string(bytes.size()) + " bytes of it";
    return false;
}

bool ScenarioData::reseed(std::uint64_t, std::string& error) {
    error = "scenario " + scenario + " cannot be reseeded in place";
    return false;
}

namespace {
bool empty_params(const core::json::Value& params) noexcept {
    return params.is_null() || (params.type() == core::json::Type::Object && params.as_object().empty());
}

std::unique_ptr<ScenarioData> build_scenario(std::string_view name, Simulation& sim, ecs::World& w, std::uint64_t seed, std::size_t entities,
                                             std::string& error, const core::json::Value& params) {
    for (const Scenario& s : registry()) {
        if (s.name != name) continue;
        if (s.create_with != nullptr) return s.create_with(sim, w, seed, entities, params, error);
        if (!empty_params(params)) { error = "scenario " + std::string(name) + " takes no parameters"; return nullptr; }
        return s.create(sim, w, seed, entities, error);
    }
    const ecs::Scenario* e = ecs::find_scenario(name);
    if (e == nullptr) { error = "unknown scenario " + std::string(name) + " (jage sim scenarios lists them)"; return nullptr; }
    if (!empty_params(params)) { error = "scenario " + std::string(name) + " takes no parameters"; return nullptr; }
    auto d = std::make_unique<EcsScenario>();
    d->run = e->create(w, seed, entities);
    System before = declared("before-step");
    before.subsystem = e->name;
    before.main = &EcsScenario::before;
    before.user = d->run.get();
    if (sim.add(before, &error) == kNoSystem) return nullptr;
    for (ecs::SystemDesc& sd : d->run->systems())
        if (sim.add(System{sd.name, sd.subsystem, Group::Simulation, 0, 0, 0, sd.query, sd.writes, sd.reads, &EcsScenario::each, nullptr, &sd}, &error) == kNoSystem) return nullptr;
    return d;
}
}  // namespace

std::unique_ptr<ScenarioData> create_scenario(std::string_view name, Simulation& sim, ecs::World& w, std::uint64_t seed, std::size_t entities,
                                              std::string& error, const core::json::Value& params) {
    std::unique_ptr<ScenarioData> d = build_scenario(name, sim, w, seed, entities, error, params);
    if (d == nullptr) return nullptr;
    d->scenario = std::string(name);
    d->seed = seed;
    d->entities = entities;
    if (!empty_params(params)) d->params = params;
    return d;
}

bool scenario_exists(std::string_view name) noexcept {
    for (const Scenario& s : registry()) if (s.name == name) return true;
    return ecs::find_scenario(name) != nullptr;
}

}  // namespace jage::sim

JAGE_BENCH_SCENE({
    .name = "sim/lod",
    .subsystem = "sim",
    .product = "engine",
    .summary = "headless patrol movement at four simulation rates, including sleeping agents",
    .steps = 120,
    .warmup = 30,
    .width = 0,
    .height = 0,
    .tiers = {},
    .parameters = jage::sim::kPatrolParameters,
    .run = &jage::sim::bench_patrol,
});

static const jage::sim::ScenarioRegistration jage_lod_scenario{jage::sim::Scenario{
    "simulation-lod", "patrol agents grouped by shared update interval and phase, including sleeping agents", 30,
    &jage::sim::create_lod, &jage::sim::create_lod_with, "periods in steps, 0 sleeps (default [1,3,10,0])"}};
static const jage::sim::ScenarioRegistration jage_multirate_scenario{jage::sim::Scenario{
    "multirate", "bodies on a 100 Hz base: control at 10 Hz, wind at 50 Hz, physics at 100 Hz, a sensor at 20 Hz, a census that replaces bodies at 1 Hz, a main-thread ledger at 10 Hz", 100,
    &jage::sim::create_multirate, &jage::sim::create_multirate_with,
    "gust: standard deviation of the 50 Hz wind gust in m/s^2 (default 0.2); drag: linear drag per second (default 0.05)"}};
JAGE_TEST_SCENE_PROBE("frame-rates", "sim", &jage::sim::probe_frame_rates);
JAGE_TEST_SCENE_PROBE("dependency-at-entry", "sim", &jage::sim::probe_dependency_at_entry);
