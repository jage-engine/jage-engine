#pragma once
// Hand-written bindings of a module (jage_module PYTHON_BINDINGS), run at import with jage.modules.<name>.
#include <nanobind/nanobind.h>
// the STL casters of the types bindings pass
#include <nanobind/stl/array.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/string_view.h>
#include <nanobind/stl/vector.h>

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"

namespace jage::python {

using BindingsFn = void (*)(nanobind::module_& root, nanobind::module_& ns);
struct BindingsRegistration {
    BindingsRegistration(std::string_view module, BindingsFn fn) noexcept;
};
// Runs every registration (the module's init does).
void run_bindings(nanobind::module_& root);

// Raise the Python exceptions of the module: JageError, StaleViewError, TypeError, ValueError.
[[noreturn]] void raise_error(std::string_view message);
[[noreturn]] void raise_stale(std::string_view message);
[[noreturn]] void raise_type(std::string_view message);
[[noreturn]] void raise_value(std::string_view message);
// First call of every binding that touches the engine: raises ThreadError off the engine thread and forwards pending diagnostics.
void enter_engine();
// After a call that ran engine code: forwards queued diagnostics to the "jage" logger and returns the text of the errors among them.
std::string flush_diagnostics();
[[nodiscard]] bool on_engine_thread() noexcept;

// The JSON document form and the Python form (dict, list, str, int, float, bool, None); python_to_json raises TypeError for other objects.
[[nodiscard]] nanobind::object json_to_python(const core::json::Value& v);
[[nodiscard]] core::json::Value python_to_json(nanobind::handle h);

void ensure_pool(unsigned workers = 0);
[[nodiscard]] const schema::Type& schema_type_of(nanobind::handle cls_or_name);
[[nodiscard]] nanobind::object value_of(std::string_view type_name, const void* raw);

struct WorldState;

// The engine objects behind a jage.World or jage.Simulation. Copies share the world; it outlives the Python object while a copy exists.
class WorldHandle {
public:
    explicit WorldHandle(std::shared_ptr<WorldState> state) noexcept : state_(std::move(state)) {}
    [[nodiscard]] bool closed() const noexcept;
    // Raise JageError when the world or simulation is closed.
    [[nodiscard]] ecs::World& world() const;
    [[nodiscard]] sim::Simulation& simulation() const;
    // The scenario's data of a simulation made from a scenario, else null.
    [[nodiscard]] sim::ScenarioData* scenario() const noexcept;
    // Ends the views of the world before the host writes or restores it; `why` (string literal) feeds StaleViewError.
    void boundary(const char* why) const noexcept;
    [[nodiscard]] nanobind::object as_simulation() const;
    [[nodiscard]] nanobind::object view(nanobind::args types, nanobind::handle write, nanobind::handle none, nanobind::handle any) const;
    friend bool operator==(const WorldHandle& a, const WorldHandle& b) noexcept { return a.state_ == b.state_; }

private:
    std::shared_ptr<WorldState> state_;
};

// The world of a jage.World or jage.Simulation object; raises TypeError for anything else.
[[nodiscard]] WorldHandle world_handle_of(nanobind::handle object);
// Like world_handle_of, but accepts only a Simulation.
[[nodiscard]] WorldHandle simulation_handle_of(nanobind::handle object);
// Shorthands of world_handle_of(object).world(), .simulation(), .scenario() and .boundary(why).
[[nodiscard]] ecs::World& world_of(nanobind::handle object);
[[nodiscard]] sim::Simulation& simulation_of(nanobind::handle object);
[[nodiscard]] sim::ScenarioData* scenario_of(nanobind::handle object);
void mark_boundary(nanobind::handle object, const char* why);

// The snapshot of a jage.Snapshot object (for sim::restore); raises TypeError for anything else.
[[nodiscard]] std::shared_ptr<const ecs::Snapshot> snapshot_of(nanobind::handle object);

}  // namespace jage::python

#define JAGE_PYTHON_BINDINGS_CONCAT2(a, b) a##b
#define JAGE_PYTHON_BINDINGS_CONCAT(a, b) JAGE_PYTHON_BINDINGS_CONCAT2(a, b)
#define JAGE_PYTHON_BINDINGS(module, fn) \
    static const ::jage::python::BindingsRegistration JAGE_PYTHON_BINDINGS_CONCAT(jage_pybind_, __LINE__){module, fn}
