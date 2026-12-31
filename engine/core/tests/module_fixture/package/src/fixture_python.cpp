
#include "jage/core/diagnostics.hpp"
#include "jage/python/bindings.hpp"

namespace {

namespace py = jage::python;
using namespace nanobind::literals;

std::size_t world_entities(nanobind::handle object) {
    py::enter_engine();
    return py::world_of(object).entity_count();
}

std::optional<std::string> scenario_name(nanobind::handle object) {
    py::enter_engine();
    const jage::sim::ScenarioData* data = py::scenario_of(object);
    if (data == nullptr) return std::nullopt;
    return data->scenario;
}

std::uint64_t simulation_step(nanobind::handle object) {
    py::enter_engine();
    return py::simulation_of(object).step();
}

void end_views(nanobind::handle object) {
    py::enter_engine();
    py::mark_boundary(object, "the fixture changed the world");
}

nanobind::object run_steps(nanobind::handle object, std::uint64_t steps) {
    py::enter_engine();
    const auto world = py::simulation_handle_of(object);
    world.boundary("the fixture stepped the simulation");
    (void)world.simulation().run(steps);
    (void)py::flush_diagnostics();
    return world.as_simulation();
}

void restore_to(nanobind::handle sim, nanobind::handle snapshot) {
    py::enter_engine();
    const py::WorldHandle w = py::world_handle_of(sim);
    const auto snap = py::snapshot_of(snapshot);
    w.boundary("the fixture restored the simulation");
    std::string error;
    if (!jage::sim::restore(snap, w.simulation(), w.scenario(), error)) py::raise_error(error);
    (void)py::flush_diagnostics();
}

std::string report_error(std::string_view text) {
    py::enter_engine();
    jage::core::emit(jage::core::Severity::Error, "fixture", text);
    return py::flush_diagnostics();
}

nanobind::object json_round_trip(nanobind::handle value) { return py::json_to_python(py::python_to_json(value)); }

void bind_fixture(nanobind::module_&, nanobind::module_& ns) {
    ns.def("fixture_answer", []() { return 42; }, "The fixture module's own binding.");
    ns.def("fixture_world_entities", &world_entities, "object"_a, "The entity count of a World or Simulation (world_of).");
    ns.def("fixture_scenario_name", &scenario_name, "simulation"_a, "The scenario data's name of a Simulation, or None (WorldHandle::scenario).");
    ns.def("fixture_step", &simulation_step, "simulation"_a, "The completed base steps of a Simulation (WorldHandle::simulation).");
    ns.def("fixture_end_views", &end_views, "world"_a, "Ends the views of a World or Simulation with a reason (WorldHandle::boundary).");
    ns.def("fixture_run", &run_steps, "simulation"_a, "steps"_a, "Steps a simulation and returns a handle to the same simulation.");
    ns.def("fixture_restore", &restore_to, "simulation"_a, "snapshot"_a, "Restores a Simulation to a Snapshot (snapshot_of).");
    ns.def("fixture_report_error", &report_error, "text"_a, "Emits an engine error and returns the errors flush_diagnostics found.");
    ns.def("fixture_json", &json_round_trip, "value"_a, "A value through python_to_json and json_to_python.");
}

}  // namespace

JAGE_PYTHON_BINDINGS("fixture", &bind_fixture);
