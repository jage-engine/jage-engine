#include <optional>
#include <tuple>
#include <vector>

#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/tuple.h>
#include <nanobind/stl/vector.h>

#include "jage/sim/run.hpp"
#include "state.hpp"

namespace jage::python {
namespace {

using namespace nb::literals;

struct PyRecording {
    sim::Recording recording;
};

// Closing the Simulation ends its observer first: an observer must not outlive the world.
template <typename T>
struct Observing {
    // Declared before holder so the observer detaches while the Simulation exists.
    WorldPtr state;
    std::shared_ptr<std::unique_ptr<T>> holder = std::make_shared<std::unique_ptr<T>>();
    void attach(const WorldPtr& s) {
        state = s;
        std::weak_ptr<std::unique_ptr<T>> weak = holder;
        s->on_close.push_back([weak] {
            if (auto h = weak.lock()) h->reset();
        });
    }
    T& get(const char* what) {
        if (*holder == nullptr) raise_error(std::string("jage: the ") + what + " ended (finished, or its simulation was closed)");
        return **holder;
    }
};

struct PyRecorder {
    Observing<sim::Recorder> obs;
};

struct PyReplay {
    Observing<sim::Replay> obs;
    nb::object manifest;
};

nb::object manifest_dict(const sim::RunManifest& m) {
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(sim::manifest_json(m), v, perr)) raise_error("jage: the manifest does not read back: " + perr.message);
    return json_to_python(v);
}

using DatasetArgs = std::tuple<std::string, std::string, std::string, std::string>;

std::vector<sim::DatasetRef> datasets_of(const std::vector<DatasetArgs>& args) {
    std::vector<sim::DatasetRef> out;
    for (const auto& [id, version, licence, file] : args) {
        sim::DatasetRef d;
        std::string error;
        if (!sim::dataset_from_file(id, version, licence, file, d, error)) raise_error(error);
        out.push_back(std::move(d));
    }
    return out;
}

nb::dict divergence_dict(const sim::Divergence& d) {
    nb::dict r;
    r["step"] = d.step;
    r["recorded"] = d.recorded;
    r["replayed"] = d.replayed;
    return r;
}

}  // namespace

void bind_record(nb::module_& m) {
    m.def("record_input", [](PyWorld& w, nb::handle input) {
        enter_engine();
        std::string error;
        if (!sim::record_input(w.state->w(), python_to_json(input), error)) raise_error(error);
    }, "world"_a, "input"_a, "An external input in the JSON form of `jage run record --inputs` (set, create, destroy, enable, disable, add, "
                             "remove), recorded as a host record of the next step.");

    nb::class_<PyRecording>(m, "Recording", "A recorded run: manifest, input log and keyframes.")
        .def_static("read", [](std::string_view dir) {
            PyRecording r;
            std::string error;
            if (!sim::read_recording(dir, r.recording, error)) raise_error(error);
            return r;
        }, "dir"_a)
        .def("write", [](const PyRecording& r, std::string_view dir) {
            std::string error;
            if (!sim::write_recording(dir, r.recording, error)) raise_error(error);
        }, "dir"_a, "Writes manifest.json, the input log and keyframes/ into the directory (each file atomically, the manifest last).")
        .def_prop_ro("manifest", [](const PyRecording& r) { return manifest_dict(r.recording.manifest); })
        .def_prop_ro("first_step", [](const PyRecording& r) { return r.recording.manifest.first_step; })
        .def_prop_ro("last_step", [](const PyRecording& r) { return r.recording.manifest.last_step; })
        .def_prop_ro("log_bytes", [](const PyRecording& r) { return r.recording.log.size(); })
        .def_prop_ro("keyframes", [](const PyRecording& r) {
            nb::list l;
            for (const sim::KeyframeRef& k : r.recording.manifest.keyframes) l.append(k.step);
            return l;
        }, "The steps of the keyframes, the first at the start, the last at the end.");

    nb::class_<PyRecorder>(m, "Recorder", "Records a Simulation from its current step.")
        .def_static("start", [](PySimulation& s, std::uint64_t keyframe_every, std::uint32_t hash_every, const std::vector<DatasetArgs>& datasets) {
            enter_engine();
            sim::Simulation& sim = s.state->s();
            sim::RecordOptions o;
            o.keyframe_every = keyframe_every;
            o.hash_every = hash_every;
            o.datasets = datasets_of(datasets);
            std::string error;
            std::unique_ptr<sim::Recorder> rec = sim::Recorder::start(sim, s.state->scenario.get(), o, error);
            (void)flush_diagnostics();
            if (rec == nullptr) raise_error(error);
            PyRecorder r;
            *r.obs.holder = std::move(rec);
            r.obs.attach(s.state);
            return r;
        }, "sim"_a, nb::kw_only(), "keyframe_every"_a = 10000, "hash_every"_a = 1, "datasets"_a = std::vector<DatasetArgs>(),
           "datasets: (id, version, licence, file) the run read besides the scenario's; the engine hashes each file's content.")
        .def_prop_ro("recording", [](PyRecorder& r) { return *r.obs.holder != nullptr && (*r.obs.holder)->recording(); })
        .def_prop_ro("first_step", [](PyRecorder& r) { return r.obs.get("recorder").first_step(); })
        .def_prop_ro("stats", [](PyRecorder& r) {
            const sim::RecordStats& s = r.obs.get("recorder").stats();
            nb::dict d;
            d["steps"] = s.steps;
            d["input_steps"] = s.input_steps;
            d["input_bytes"] = s.input_bytes;
            d["hashes"] = s.hashes;
            d["keyframes"] = s.keyframes;
            d["keyframe_bytes"] = s.keyframe_bytes;
            return d;
        })
        .def("finish", [](PyRecorder& r) {
            enter_engine();
            PyRecording out;
            std::string error;
            const bool ok = r.obs.get("recorder").finish(out.recording, error);
            (void)flush_diagnostics();
            r.obs.holder->reset();
            if (!ok) raise_error(error);
            return out;
        }, "Ends the recording at the simulation's current step (a keyframe there) and detaches.");

    nb::class_<PyReplay>(m, "Replay", "Replays a Recording into a Simulation, comparing every recorded hash.")
        .def("__init__", [](PyReplay* self, const PyRecording& rec, bool strict, bool stop_on_divergence, std::optional<std::vector<DatasetArgs>> datasets) {
            enter_engine();
            sim::ReplayOptions o;
            o.strict = strict;
            o.stop_on_divergence = stop_on_divergence;
            std::vector<sim::DatasetRef> host;
            if (datasets) {
                host = datasets_of(*datasets);
                o.host_datasets = &host;
            }
            std::string error;
            std::unique_ptr<sim::Replay> rp = sim::Replay::open(rec.recording, o, error);
            (void)flush_diagnostics();
            if (rp == nullptr) raise_error(error);
            new (self) PyReplay();
            self->manifest = manifest_dict(rp->manifest());
            *self->obs.holder = std::move(rp);
        }, "recording"_a, nb::kw_only(), "strict"_a = false, "stop_on_divergence"_a = true, "datasets"_a = nb::none())
        .def_prop_ro("manifest", [](const PyReplay& r) { return r.manifest; })
        .def_prop_ro("differences", [](PyReplay& r) {
            nb::list l;
            for (const sim::VersionDifference& d : r.obs.get("replay").differences()) {
                nb::dict x;
                x["what"] = d.what;
                x["recorded"] = d.recorded;
                x["current"] = d.current;
                l.append(x);
            }
            return l;
        }, "Engine, modules, build and datasets that differ from the recording's (reported before a replay runs).")
        .def("simulation", [](PyReplay& r) {
            enter_engine();
            ensure_pool();
            sim::Replay& rp = r.obs.get("replay");
            const sim::RunManifest& man = rp.manifest();
            if (man.scenario.empty()) raise_error("jage: the recording has no scenario: attach the replay to a Simulation with the recorded systems");
            PySimulation s = make_simulation(man.scenario, man.seed, man.entities, man.base_hz, nb::int_(man.epoch_ns), json_to_python(man.params));
            std::string error;
            if (!rp.attach(s.state->s(), s.state->scenario.get(), error)) raise_error(error);
            (void)flush_diagnostics();
            r.obs.attach(s.state);
            return s;
        }, "A Simulation of the recording's scenario at its start keyframe with the replay attached.")
        .def("attach", [](PyReplay& r, PySimulation& s) {
            enter_engine();
            std::string error;
            s.state->boundary("a replay restored the start keyframe");
            if (!r.obs.get("replay").attach(s.state->s(), s.state->scenario.get(), error)) raise_error(error);
            (void)flush_diagnostics();
            r.obs.attach(s.state);
        }, "sim"_a, "Restores the start keyframe into a Simulation with the recorded systems and observes it.")
        .def("seek", [](PyReplay& r, std::uint64_t step) {
            enter_engine();
            sim::Replay& rp = r.obs.get("replay");
            if (rp.simulation() == nullptr) raise_error("jage: the replay is not attached to a Simulation");
            if (r.obs.state) r.obs.state->boundary("a replay seeked");
            std::string error;
            bool ok = false;
            {
                nb::gil_scoped_release release;
                ok = rp.seek(step, error);
            }
            (void)flush_diagnostics();
            if (!ok && !rp.diverged()) raise_error(error);
            return ok;
        }, "step"_a, "To a step through the nearest keyframe; False when a divergence stopped it before (see divergence).")
        .def("run_to_end", [](PyReplay& r) {
            enter_engine();
            sim::Replay& rp = r.obs.get("replay");
            if (rp.simulation() == nullptr) raise_error("jage: the replay is not attached to a Simulation");
            if (r.obs.state) r.obs.state->boundary("a replay ran");
            std::uint64_t steps = 0;
            {
                nb::gil_scoped_release release;
                steps = rp.run_to_end();
            }
            (void)flush_diagnostics();
            return steps;
        })
        .def_prop_ro("first_step", [](PyReplay& r) { return r.obs.get("replay").first_step(); })
        .def_prop_ro("last_step", [](PyReplay& r) { return r.obs.get("replay").last_step(); })
        .def_prop_ro("diverged", [](PyReplay& r) { return r.obs.get("replay").diverged(); })
        .def_prop_ro("divergence", [](PyReplay& r) { return divergence_dict(r.obs.get("replay").divergence()); })
        .def_prop_ro("checked_steps", [](PyReplay& r) { return r.obs.get("replay").checked_steps(); })
        .def_prop_ro("applied_inputs", [](PyReplay& r) { return r.obs.get("replay").applied_inputs(); })
        .def("close", [](PyReplay& r) { enter_engine(); r.obs.holder->reset(); });
}

}  // namespace jage::python
