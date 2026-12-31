#!/usr/bin/env python3
"""Usage: check_python.py <build python dir>"""
import os
import sys

root = sys.argv[1]
sys.path.insert(0, root)

import jage  # noqa: E402
import jage.modules.fixture as fixture  # noqa: E402
import jage_fixture  # noqa: E402

ship = fixture.FixtureShip(speed=3.5)
assert ship.speed == 3.5, ship
assert jage.types.FixtureShip is fixture.FixtureShip
assert fixture.FixtureShip.schema_module == "fixture", fixture.FixtureShip.schema_module
assert fixture.fixture_answer() == 42
assert jage_fixture.answer() == 42 + 2
w = jage.World()
e = w.create([fixture.FixtureShip])
assert w.get(e, fixture.FixtureShip).speed == 2.0
assert w.view(fixture.FixtureShip).blocks[0].rows == 1
assert jage.cli.fixture_module().ok
stub = open(os.path.join(root, "jage", "_jage", "modules", "fixture.pyi"), encoding="utf-8").read()
assert "FixtureShip" in stub and "def fixture_answer() -> int" in stub, stub

# the module binding API of jage/python/bindings.hpp
import threading  # noqa: E402


def raises(exc, fn, *args):
    try:
        fn(*args)
    except exc as e:
        return str(e)
    raise AssertionError(f"{fn.__name__} must raise {exc.__name__}")


sim = jage.Simulation("ecs-churn", seed=3, entities=50)
assert fixture.fixture_world_entities(sim) == fixture.fixture_world_entities(sim.world) > 0
assert fixture.fixture_scenario_name(sim) == "ecs-churn" and fixture.fixture_scenario_name(jage.Simulation()) is None
assert fixture.fixture_step(sim) == 0
assert fixture.fixture_run(sim, 2).step_count == sim.step_count == 2
raises(TypeError, fixture.fixture_world_entities, 42)
raises(TypeError, fixture.fixture_run, sim.world, 1)
snap = sim.capture()
sim.step(3)
fixture.fixture_restore(sim, snap)
assert sim.step_count == 2
raises(TypeError, fixture.fixture_restore, sim, sim)

w = jage.World()
w.create([fixture.FixtureShip])
view = w.view(fixture.FixtureShip)
fixture.fixture_end_views(w)
assert "the fixture changed the world" in raises(jage.StaleViewError, lambda: view.blocks)

found = []
thread = threading.Thread(target=lambda: found.append(raises(jage.ThreadError, fixture.fixture_world_entities, sim)))
thread.start()
thread.join()
assert len(found) == 1, found
assert "fixture boom" in fixture.fixture_report_error("fixture boom")
doc = {"a": [1, 2.5, "x", None, True], "b": {"c": -3}}
assert fixture.fixture_json(doc) == doc
print("fixture python: ok")
