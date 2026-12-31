#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "runtime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/sim/sim.hpp"

namespace jage::python {

struct Errors {
    nb::object jage_error, stale_view, thread_error;
};
Errors& errors();
// The importing thread becomes the engine thread.
void install_engine_thread();

// Members are destroyed in reverse order: scenario, simulation, world.
struct WorldState {
    std::unique_ptr<ecs::World> world;
    std::unique_ptr<sim::Simulation> sim;
    std::unique_ptr<sim::ScenarioData> scenario;
    // Read by views on any thread; written on the engine thread.
    std::atomic<std::uint64_t> epoch{1};
    std::atomic<bool> closed{false};
    // Observers (recorder, replay) end before the world.
    std::vector<std::function<void()>> on_close;
    // storages handed to pins, with their bytes: World.memory reports the ones the world no longer uses
    std::vector<std::pair<std::weak_ptr<const void>, std::size_t>> pinned;
    // `why` must be a string literal.
    void boundary(const char* why) noexcept {
        reason.store(why, std::memory_order_relaxed);
        epoch.fetch_add(1, std::memory_order_release);
    }
    [[nodiscard]] std::string last_reason() const { return reason.load(std::memory_order_relaxed); }
    [[nodiscard]] ecs::World& w() {
        if (closed || world == nullptr) raise_error("jage: the world is closed");
        return *world;
    }
    [[nodiscard]] sim::Simulation& s() {
        if (closed || sim == nullptr) raise_error("jage: the simulation is closed");
        return *sim;
    }
    void close();

private:
    std::atomic<const char*> reason{"the world changed"};
};
using WorldPtr = std::shared_ptr<WorldState>;

struct ViewToken {
    std::weak_ptr<WorldState> state;
    std::uint64_t epoch = 0;
    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] std::string reason() const;
    void check() const;  // raises StaleViewError
};

// Keeps chunk memory alive while an export refers to it, so a stale array never reads freed memory.
struct Pin {
    std::shared_ptr<const void> storage;
    const std::uint8_t* base = nullptr;
    std::size_t bytes = 0;
    bool writable = false;
    ViewToken token;
};

[[nodiscard]] nb::object dtype_of(const schema::Type& t);

// The Python side's array factory (jage._views.ComponentArray.make), installed at import.
void set_array_factory(nb::object factory);
[[nodiscard]] nb::object make_array(const ViewToken& token, nb::handle pin, nb::handle dtype, nb::handle shape, std::size_t offset, nb::handle strides);

// Registered with atexit.
void release_python_statics();

void bind_world(nb::module_& m);
void bind_sim(nb::module_& m);
void bind_record(nb::module_& m);
void bind_cli(nb::module_& m);
void bind_editor(nb::module_& m);  // a no-op in a build without the editor
void bind_render(nb::module_& m);  // a no-op in a build without the renderer
[[nodiscard]] nb::object view_of(const WorldPtr& state, nb::args types, nb::handle write, nb::handle none, nb::handle any);

// The World and Simulation objects of Python.
struct PyWorld {
    WorldPtr state;
};
struct PySimulation {
    WorldPtr state;
};
[[nodiscard]] WorldPtr new_world_state();
// A Simulation of a scenario of the registry, or an empty one (jage.Simulation, Replay.simulation)
[[nodiscard]] PySimulation make_simulation(std::optional<std::string> scenario, std::uint64_t seed, std::size_t entities, std::optional<std::uint32_t> base_hz, nb::handle epoch, nb::handle params);

}  // namespace jage::python
