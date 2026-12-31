#include <nanobind/ndarray.h>
#include <nanobind/stl/tuple.h>

#include "jage/core/rng.hpp"
#include "jage/core/version.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/jobs/jobs.hpp"
#include "snapshot.hpp"
#include "state.hpp"

namespace jage::python {
namespace {

using namespace nb::literals;

std::int64_t utc_of(nb::handle h) {
    if (nb::isinstance<nb::str>(h)) {
        std::int64_t ns = 0;
        const std::string text = nb::cast<std::string>(h);
        if (!sim::parse_utc(text, ns)) raise_value("jage: not a UTC time (YYYY-MM-DDTHH:MM:SS[.fffffffff]Z): " + text);
        return ns;
    }
    return nb::cast<std::int64_t>(h);
}

sim::TimeState time_state_of(nb::handle h) {
    const schema::Type* t = schema::find_type(std::string_view("SimTimeState"));
    if (t == nullptr) raise_error("jage: SimTimeState is not registered");
    sim::TimeState s;
    if (!value_type_ops(*t).from_python(h, &s)) raise_type("jage: expected a jage.types.SimTimeState");
    return s;
}

// Views end before the GIL is released: the pool writes the chunks.
template <typename Fn>
auto stepping(const WorldPtr& state, Fn&& fn) {
    enter_engine();
    (void)state->s();
    ensure_pool();
    state->boundary("the simulation stepped");
    using R = decltype(fn());
    R r;
    {
        nb::gil_scoped_release release;
        r = fn();
    }
    (void)flush_diagnostics();
    return r;
}

nb::object scenario_info(const sim::ScenarioData* d) {
    if (d == nullptr) return nb::none();
    nb::dict r;
    r["name"] = d->scenario;
    r["seed"] = d->seed;
    r["entities"] = d->entities;
    r["params"] = json_to_python(d->params);
    return r;
}

template <typename T, typename Fn>
nb::object fill_array(std::size_t n, Fn&& fn) {
    auto* data = new T[std::max<std::size_t>(n, 1)];
    for (std::size_t i = 0; i < n; ++i) data[i] = fn();
    nb::capsule owner(data, [](void* p) noexcept { delete[] static_cast<T*>(p); });
    return nb::cast(nb::ndarray<nb::numpy, T, nb::ndim<1>>(data, {n}, owner));
}

std::string tag_text(std::uint32_t tag) {
    std::string s(4, ' ');
    for (int i = 0; i < 4; ++i) s[static_cast<std::size_t>(i)] = static_cast<char>((tag >> (8 * i)) & 0xFF);
    return s;
}

}  // namespace

PySimulation make_simulation(std::optional<std::string> scenario, std::uint64_t seed, std::size_t entities, std::optional<std::uint32_t> base_hz,
                             nb::handle epoch, nb::handle params) {
    enter_engine();
    ensure_pool();
    WorldPtr st = new_world_state();
    const std::uint32_t hz = base_hz ? *base_hz : (scenario ? sim::scenario_base_hz(*scenario) : sim::kDefaultBaseHz);
    const std::int64_t epoch_ns = epoch.is_none() ? 0 : utc_of(epoch);
    if (hz == 0 || hz > sim::kMaxBaseHz) raise_value("jage: base_hz must be 1 to 1000000");
    st->sim = std::make_unique<sim::Simulation>(*st->world, hz, epoch_ns);
    if (!scenario && !params.is_none()) raise_value("jage: parameters need a scenario");
    if (scenario) {
        std::string error;
        const core::json::Value p = params.is_none() ? core::json::Value() : python_to_json(params);
        st->scenario = sim::create_scenario(*scenario, *st->sim, *st->world, seed, entities, error, p);
        if (st->scenario == nullptr) {
            const std::string diag = flush_diagnostics();
            raise_error(error.empty() ? diag : error);
        }
    }
    (void)flush_diagnostics();
    return PySimulation{std::move(st)};
}

void bind_sim(nb::module_& m) {
    m.def("start", [](unsigned workers) {
        enter_engine();
        ensure_pool(workers);
        return jobs::worker_count();
    }, "workers"_a = 0, "Starts the job pool on the engine thread (0: one worker per hardware thread); returns the worker count. "
                        "The first World or Simulation starts it with every hardware thread.");
    m.def("stop", []() {
        enter_engine();
        if (jobs::outstanding() != 0) raise_error("jage: the job pool has outstanding jobs");
        jobs::stop();
    }, "Stops the job pool (the engine runs jobs inline until the next start).");
    m.def("worker_count", []() { return jobs::worker_count(); });
    // os.register_at_fork: the pool stops before a fork (a child would inherit workers that do not exist) and restarts after
    static unsigned workers_before_fork = 0;
    m.def("_before_fork", []() {
        workers_before_fork = 0;
        if (!on_engine_thread() || !jobs::started() || jobs::outstanding() != 0) return;
        workers_before_fork = jobs::worker_count();
        jobs::stop();
    });
    m.def("_after_fork_in_parent", []() {
        if (workers_before_fork != 0) jobs::start(workers_before_fork);
    });
    m.def("version", []() { return std::string(core::version_string()); }, "The engine version with its commit (jage version).");
    m.def("profile", []() { return std::string(core::profile_name()); }, "The build profile (editor, game, server, host, bake).");
    m.def("scenarios", []() {
        nb::list l;
        for (const sim::Scenario& s : sim::scenarios()) {
            nb::dict d;
            d["name"] = std::string(s.name);
            d["summary"] = std::string(s.summary);
            d["base_hz"] = s.base_hz;
            d["kind"] = "simulation";
            d["params_doc"] = std::string(s.params_doc);
            l.append(d);
        }
        for (const ecs::Scenario& s : ecs::scenarios()) {
            nb::dict d;
            d["name"] = std::string(s.name);
            d["summary"] = std::string(s.summary);
            d["base_hz"] = sim::scenario_base_hz(s.name);
            d["kind"] = "ecs";
            d["params_doc"] = std::string();
            l.append(d);
        }
        return l;
    }, "The scenarios of this build: the time domain's and the ECS determinism scenarios (manual chapters 17 and 06).");
    m.def("format_utc", [](std::int64_t ns) { return sim::format_utc(ns); }, "ns"_a);
    m.def("parse_utc", [](std::string_view text) {
        std::int64_t ns = 0;
        if (!sim::parse_utc(text, ns)) raise_value("jage: not a UTC time: " + std::string(text));
        return ns;
    }, "text"_a);

    nb::class_<PySnapshot>(m, "Snapshot", "An immutable world snapshot (manual chapter 06 \"Snapshots\"): bytes, a file, sections.")
        .def_static("from_bytes", [](nb::bytes b) {
            std::vector<std::uint8_t> bytes(static_cast<const std::uint8_t*>(b.data()), static_cast<const std::uint8_t*>(b.data()) + b.size());
            std::string error;
            auto s = ecs::Snapshot::open(std::move(bytes), error);
            if (s == nullptr) raise_error(error);
            return PySnapshot{std::move(s)};
        }, "data"_a)
        .def_static("read", [](std::string_view path) {
            std::string error;
            auto s = ecs::Snapshot::read_file(path, error);
            if (s == nullptr) raise_error(error);
            return PySnapshot{std::move(s)};
        }, "path"_a)
        .def("write", [](const PySnapshot& s, std::string_view path) {
            std::string error;
            if (!s.snapshot->write_file(path, error)) raise_error(error);
        }, "path"_a, "Writes the file atomically (temp file plus rename).")
        .def("to_bytes", [](const PySnapshot& s) { return nb::bytes(s.snapshot->bytes().data(), s.snapshot->bytes().size()); })
        .def_prop_ro("size", [](const PySnapshot& s) { return s.snapshot->bytes().size(); })
        .def_prop_ro("sections", [](const PySnapshot& s) {
            nb::list l;
            for (const std::uint32_t tag : {ecs::kWorldSection, sim::kTimeSection, sim::kScenarioSection, sim::kScenarioStateSection})
                if (s.snapshot->has(tag)) l.append(tag_text(tag));
            return l;
        })
        .def_prop_ro("scenario", [](const PySnapshot& s) -> nb::object {
            sim::SnapshotScenario sc;
            std::string error;
            if (!sim::snapshot_scenario(*s.snapshot, sc, error)) return nb::none();
            nb::dict d;
            d["name"] = sc.name;
            d["seed"] = sc.seed;
            d["entities"] = sc.entities;
            d["params"] = json_to_python(sc.params);
            return d;
        })
        .def_prop_ro("time_state", [](const PySnapshot& s) -> nb::object {
            sim::TimeState t;
            std::string error;
            if (!sim::snapshot_time(*s.snapshot, t, error)) return nb::none();
            return value_of("SimTimeState", &t);
        });

    nb::class_<PySimulation>(m, "Simulation", "A world with its clock and systems (manual chapter 17): a scenario's start state and systems, "
                                              "or an empty world at a base rate.")
        .def("__init__", [](PySimulation* self, std::optional<std::string> scenario, std::uint64_t seed, std::size_t entities,
                            std::optional<std::uint32_t> base_hz, nb::handle epoch, nb::handle params) {
            new (self) PySimulation(make_simulation(std::move(scenario), seed, entities, base_hz, epoch, params));
        }, "scenario"_a = nb::none(), nb::kw_only(), "seed"_a = 1, "entities"_a = 2000, "base_hz"_a = nb::none(), "epoch"_a = nb::none(),
           "params"_a = nb::none())
        .def_static("from_snapshot", [](const PySnapshot& snap, bool fork, std::optional<std::uint64_t> seed) {
            enter_engine();
            ensure_pool();
            WorldPtr st = new_world_state();
            sim::TimeState ts;
            std::string error;
            if (!sim::snapshot_time(*snap.snapshot, ts, error)) raise_error(error);
            st->sim = std::make_unique<sim::Simulation>(*st->world, ts.base_hz, ts.epoch_ns);
            sim::RestoreOptions o;
            o.fork = fork;
            o.reseed = seed.has_value();
            o.seed = seed.value_or(0);
            st->scenario = sim::restore_scenario(snap.snapshot, *st->sim, *st->world, error, o);
            if (st->scenario == nullptr) raise_error(error);
            (void)flush_diagnostics();
            return PySimulation{std::move(st)};
        }, "snapshot"_a, nb::kw_only(), "fork"_a = false, "seed"_a = nb::none(),
           "A new run of the snapshot's scenario from its state (sim::restore_scenario); fork maps the chunk images copy-on-write, "
           "seed reseeds the scenario's streams (what-if branches).")
        .def_prop_ro("world", [](const PySimulation& s) { return PyWorld{s.state}; })
        .def("close", [](PySimulation& s) { enter_engine(); s.state->close(); })
        .def_prop_ro("closed", [](const PySimulation& s) { return s.state->closed.load(); })
        .def_prop_ro("scenario", [](const PySimulation& s) { return scenario_info(s.state->scenario.get()); })
        .def("outcome", [](PySimulation& s) -> nb::object {
            enter_engine();
            (void)s.state->s();
            if (s.state->scenario == nullptr) return nb::dict();
            core::json::Object o;
            s.state->scenario->outcome(o);
            return json_to_python(core::json::Value(std::move(o)));
        }, "What the scenario measured so far (ScenarioData::outcome).")
        .def("step", [](PySimulation& s, std::uint64_t steps) { return stepping(s.state, [&] { return s.state->sim->run(steps); }); },
             "steps"_a = 1, "Runs base steps (the GIL is released); returns the steps run (fewer at a stop point).")
        .def("run_until", [](PySimulation& s, std::uint64_t step) { return stepping(s.state, [&] { return s.state->sim->run_until(step); }); }, "step"_a)
        .def("run_until_utc", [](PySimulation& s, nb::handle utc) {
            const std::int64_t ns = utc_of(utc);
            return stepping(s.state, [&] { return s.state->sim->run_until_utc(ns); });
        }, "utc"_a, "Runs to the first step ending at or after the UTC time (text or POSIX nanoseconds).")
        .def_prop_ro("step_count", [](PySimulation& s) { enter_engine(); return s.state->s().step(); }, "Completed base steps.")
        .def_prop_ro("now_ns", [](PySimulation& s) { enter_engine(); return s.state->s().now_ns(); })
        .def_prop_ro("now_utc", [](PySimulation& s) { enter_engine(); return sim::format_utc(s.state->s().now_ns()); })
        .def_prop_ro("base_hz", [](PySimulation& s) { enter_engine(); return s.state->s().clock().base_hz; })
        .def_prop_ro("clock", [](PySimulation& s) { enter_engine(); sim::Clock c = s.state->s().clock(); return value_of("SimClock", &c); })
        .def_prop_ro("time_state", [](PySimulation& s) { enter_engine(); sim::TimeState t = s.state->s().state(); return value_of("SimTimeState", &t); })
        .def("restore_time", [](PySimulation& s, nb::handle state) {
            enter_engine();
            std::string error;
            if (!s.state->s().restore(time_state_of(state), error)) raise_error(error);
        }, "state"_a, "Restores the clock and the time control (the world is restored by its snapshot).")
        .def_prop_rw("paused", [](PySimulation& s) { enter_engine(); return s.state->s().paused(); },
                     [](PySimulation& s, bool p) { enter_engine(); s.state->s().pause(p); })
        .def("stop_at", [](PySimulation& s, std::uint64_t step) { enter_engine(); s.state->s().stop_at(step); }, "step"_a)
        .def("stop_at_utc", [](PySimulation& s, nb::handle utc) { enter_engine(); s.state->s().stop_at_utc(utc_of(utc)); }, "utc"_a)
        .def_prop_ro("stop_step", [](PySimulation& s) { enter_engine(); return s.state->s().stop_step(); })
        .def("set_scale", [](PySimulation& s, std::uint32_t num, std::uint32_t den) {
            enter_engine();
            if (!s.state->s().set_scale(num, den)) raise_value("jage: the scale is num / den with both 1 to 1000000");
        }, "num"_a, "den"_a = 1)
        .def_prop_rw("pace", [](PySimulation& s) { enter_engine(); return std::string(sim::pace_name(s.state->s().pace())); },
                     [](PySimulation& s, std::string_view p) {
                         enter_engine();
                         if (p == "realtime") s.state->s().set_pace(sim::Pace::RealTime);
                         else if (p == "unbounded") s.state->s().set_pace(sim::Pace::Unbounded);
                         else raise_value("jage: pace is realtime or unbounded");
                     })
        .def("frame", [](PySimulation& s, std::int64_t real_ns) {
            const sim::FrameResult r = stepping(s.state, [&] { return s.state->sim->frame(real_ns); });
            nb::dict d;
            d["steps"] = r.steps;
            d["alpha"] = r.alpha;
            d["behind"] = r.behind;
            d["stopped"] = r.stopped;
            return d;
        }, "real_ns"_a, "One host frame of real_ns real nanoseconds (the game loop of chapter 17).")
        .def("systems", [](PySimulation& s) {
            enter_engine();
            nb::list l;
            for (const sim::SystemInfo& i : s.state->s().systems()) {
                nb::dict d;
                d["name"] = std::string(i.name);
                d["subsystem"] = std::string(i.subsystem);
                d["group"] = std::string(sim::group_name(i.group));
                d["hz"] = i.hz;
                d["period"] = i.period;
                d["phase"] = i.phase;
                d["order"] = i.order;
                d["main"] = i.main;
                d["runs"] = i.runs;
                l.append(d);
            }
            return l;
        })
        .def("hash", [](PySimulation& s) { enter_engine(); return ecs::world_hash(s.state->w()); }, "The world hash after the last step.")
        .def("capture", [](PySimulation& s) {
            enter_engine();
            std::vector<std::uint8_t> bytes;
            std::string error;
            if (!sim::capture(s.state->s(), s.state->scenario.get(), bytes, error)) raise_error(error);
            auto snap = ecs::Snapshot::open(std::move(bytes), error);
            if (snap == nullptr) raise_error(error);
            return PySnapshot{std::move(snap)};
        }, "A snapshot of the world, the clock and the scenario (sim::capture), between steps.")
        .def("restore", [](PySimulation& s, const PySnapshot& snap, bool fork, std::optional<std::uint64_t> seed) {
            enter_engine();
            sim::RestoreOptions o;
            o.fork = fork;
            o.reseed = seed.has_value();
            o.seed = seed.value_or(0);
            std::string error;
            s.state->boundary("the simulation was restored");
            if (!sim::restore(snap.snapshot, s.state->s(), s.state->scenario.get(), error, o)) raise_error(error);
            (void)flush_diagnostics();
        }, "snapshot"_a, nb::kw_only(), "fork"_a = false, "seed"_a = nb::none(),
           "Puts the world, the clock and the scenario's state back (all or nothing): an environment's reset.");

    nb::class_<core::Rng>(m, "Rng", "A deterministic random stream (Philox4x64-10, manual chapter 02 \"Random numbers\"): "
                                    "a pure function of (seed, subsystem, entity, index).")
        .def("__init__", [](core::Rng* self, std::uint64_t seed, nb::handle subsystem, std::uint64_t entity, std::uint64_t index) {
            const std::uint64_t sub = nb::isinstance<nb::str>(subsystem) ? core::fnv1a64(nb::cast<std::string>(subsystem)) : nb::cast<std::uint64_t>(subsystem);
            new (self) core::Rng(core::Rng::stream(seed, sub, entity, index));
        }, "seed"_a, "subsystem"_a, "entity"_a = 0, "index"_a = 0)
        .def_prop_ro("state", [](const core::Rng& r) {
            const core::RngState& s = r.state();
            return nb::make_tuple(s.key0, s.key1, s.entity, s.index, s.block, s.position);
        }, "(seed, subsystem hash, entity, index, block, position): Rng.from_state resumes with the same next value.")
        .def_static("from_state", [](std::uint64_t key0, std::uint64_t key1, std::uint64_t entity, std::uint64_t index, std::uint64_t block, std::uint32_t position) {
            if (position > 3) raise_value("jage: position is 0 to 3");
            return core::Rng::from_state(core::RngState{key0, key1, entity, index, block, position});
        }, "key0"_a, "key1"_a, "entity"_a, "index"_a, "block"_a, "position"_a)
        .def("jump", &core::Rng::jump, "count"_a)
        .def("next_u64", &core::Rng::next_u64)
        .def("next_u32", &core::Rng::next_u32)
        .def("below", &core::Rng::below, "n"_a)
        .def("range", &core::Rng::range, "lo"_a, "hi"_a)
        .def("chance", &core::Rng::chance, "p"_a)
        .def("uniform", [](core::Rng& r, double lo, double hi) { return r.uniform(lo, hi); }, "lo"_a = 0.0, "hi"_a = 1.0)
        .def("normal", [](core::Rng& r, double mean, double stddev) { return r.normal(mean, stddev); }, "mean"_a = 0.0, "stddev"_a = 1.0)
        .def("exponential", &core::Rng::exponential, "rate"_a)
        .def("u64_array", [](core::Rng& r, std::size_t n) { return fill_array<std::uint64_t>(n, [&] { return r.next_u64(); }); }, "n"_a)
        .def("uniform_array", [](core::Rng& r, std::size_t n, double lo, double hi) { return fill_array<double>(n, [&] { return r.uniform(lo, hi); }); },
             "n"_a, "lo"_a = 0.0, "hi"_a = 1.0)
        .def("normal_array", [](core::Rng& r, std::size_t n, double mean, double stddev) { return fill_array<double>(n, [&] { return r.normal(mean, stddev); }); },
             "n"_a, "mean"_a = 0.0, "stddev"_a = 1.0)
        .def("__eq__", [](const core::Rng& a, const core::Rng& b) { return a == b; });
}

}  // namespace jage::python
