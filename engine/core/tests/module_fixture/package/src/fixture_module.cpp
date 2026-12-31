// A command, a test-scene probe and a world system in a module's own sources.
#include "fixture_module.hpp"

#include <cstddef>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/version.hpp"
#include "jage/python/generator.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"

struct FixtureShip {
    double speed = 2;
    jage::schema::Vec3d where{};
};
JAGE_COMPONENT(FixtureShip, 1) { JAGE_FIELD(speed).doc("knots"); JAGE_FIELD(where).ecef(); }
JAGE_SYSTEM("fixture.drift", "fixture") { s.writes<FixtureShip>().doc("moves every FixtureShip along x at its speed and reports the first step that moved one"); }

namespace jage_fixture {

bool engine_identity_is_visible() noexcept {
    return !jage::core::build_commit().empty() && jage::core::version_string() == std::string(jage::core::version_name()) + "+" + std::string(jage::core::build_commit());
}

}  // namespace jage_fixture

namespace {

int cmd_fixture_module(std::span<const std::string_view>) {
    const auto text = jage::core::version_string();
    std::printf("fixture module on engine %.*s\n", static_cast<int>(text.size()), text.data());
    return jage_fixture::engine_identity_is_visible() ? 0 : 1;
}

struct Drift {
    jage::ecs::Query ships;
    bool reported = false;
    explicit Drift(jage::ecs::World& world) : ships(world, jage::ecs::QueryDesc{{jage::ecs::type_id<FixtureShip>()}, {}, {}, {}}) {}
};

void drift(jage::ecs::World&, const jage::sim::Tick& tick, void* user) {
    auto& d = *static_cast<Drift*>(user);
    std::size_t moved = 0;
    for (jage::ecs::ChunkView& v : d.ships.chunks()) {
        for (FixtureShip& ship : v.get<FixtureShip>()) ship.where.x += ship.speed * tick.dt;
        moved += v.count;
    }
    if (moved == 0 || d.reported) return;
    d.reported = true;
    // a warning, since the player prints nothing below one
    jage::core::emit(jage::core::Severity::Warning, "fixture", "fixture.drift moved " + std::to_string(moved) + " ships at step " + std::to_string(tick.step));
}

std::shared_ptr<void> attach_drift(jage::sim::Simulation& simulation) {
    auto d = std::make_shared<Drift>(simulation.world());
    jage::sim::System s = jage::sim::declared("fixture.drift");
    s.main = &drift;
    s.user = d.get();
    std::string error;
    if (simulation.add(std::move(s), &error) == jage::sim::kNoSystem) {
        jage::core::emit(jage::core::Severity::Error, "fixture", "fixture.drift: " + error);
        return nullptr;
    }
    return d;
}

}  // namespace

static const jage::schema::Registration fixture_drift_registration{[] { jage::sim::register_world_systems(&attach_drift); }};

static void fixture_python_stubs(jage::python::GeneratorOutput& out) {
    out.stubs.emplace_back("modules/fixture",
                           "from typing import Any\n\n"
                           "def fixture_answer() -> int: ...\n"
                           "def fixture_world_entities(object: Any) -> int: ...\n"
                           "def fixture_scenario_name(simulation: Any) -> str | None: ...\n"
                           "def fixture_step(simulation: Any) -> int: ...\n"
                           "def fixture_end_views(world: Any) -> None: ...\n"
                           "def fixture_run(simulation: Any, steps: int) -> Any: ...\n"
                           "def fixture_restore(simulation: Any, snapshot: Any) -> None: ...\n"
                           "def fixture_report_error(text: str) -> str: ...\n"
                           "def fixture_json(value: Any) -> Any: ...\n");
    out.reference += "## Module fixture\n\n`jage.modules.fixture.fixture_answer()`: the fixture module's own binding. The other `fixture_*` functions use the module binding API of `jage/python/bindings.hpp` (manual chapter 20, \"Modules\").\n\n";
}
JAGE_PYTHON_GENERATOR_EXTENSION("fixture", &fixture_python_stubs);

JAGE_COMMAND("fixture-module", "fixture", "print the engine version the fixture module is built on", "", &cmd_fixture_module, None);
JAGE_TEST_SCENE_PROBE("fixture-module", "fixture", &jage_fixture::engine_identity_is_visible);
