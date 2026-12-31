#include "snapshot.hpp"
#include "state.hpp"

namespace jage::python {

bool WorldHandle::closed() const noexcept { return state_->closed || state_->world == nullptr; }
ecs::World& WorldHandle::world() const { return state_->w(); }
sim::Simulation& WorldHandle::simulation() const { return state_->s(); }
sim::ScenarioData* WorldHandle::scenario() const noexcept { return state_->scenario.get(); }
void WorldHandle::boundary(const char* why) const noexcept { state_->boundary(why); }

WorldHandle world_handle_of(nb::handle object) {
    if (nb::isinstance<PySimulation>(object)) return WorldHandle(nb::cast<PySimulation&>(object).state);
    if (nb::isinstance<PyWorld>(object)) return WorldHandle(nb::cast<PyWorld&>(object).state);
    raise_type("jage: expected a jage.Simulation or jage.World");
}

ecs::World& world_of(nb::handle object) { return world_handle_of(object).world(); }
sim::Simulation& simulation_of(nb::handle object) { return world_handle_of(object).simulation(); }
sim::ScenarioData* scenario_of(nb::handle object) { return world_handle_of(object).scenario(); }
void mark_boundary(nb::handle object, const char* why) { world_handle_of(object).boundary(why); }

WorldHandle simulation_handle_of(nb::handle object) {
    if (!nb::isinstance<PySimulation>(object)) raise_type("jage: expected a jage.Simulation");
    return WorldHandle(nb::cast<PySimulation&>(object).state);
}

nb::object WorldHandle::as_simulation() const {
    (void)simulation();
    return nb::cast(PySimulation{state_});
}

nb::object WorldHandle::view(nb::args types, nb::handle write, nb::handle none, nb::handle any) const {
    return view_of(state_, types, write, none, any);
}

std::shared_ptr<const ecs::Snapshot> snapshot_of(nb::handle object) {
    if (!nb::isinstance<PySnapshot>(object)) raise_type("jage: expected a jage.Snapshot");
    return nb::cast<PySnapshot&>(object).snapshot;
}

}  // namespace jage::python
