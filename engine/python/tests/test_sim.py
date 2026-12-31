from __future__ import annotations

import os
import threading
import time
import unittest

import numpy as np

import jage
from test_temp import temp_dir


def cli_step_hashes(output: str) -> list[int]:
    return [int(line.split()[2], 16) for line in output.splitlines() if line.startswith("step ") and len(line.split()) == 3]


def run_hashes(sim: jage.Simulation, steps: int) -> list[int]:
    out = []
    for _ in range(steps):
        sim.step()
        out.append(sim.hash())
    return out


class Hashes(unittest.TestCase):
    def test_python_steps_give_the_cpp_hash_sequence(self) -> None:
        for scenario, entities in (("ecs-churn", 600), ("multirate", 20)):
            r = jage.cli.sim("--scenario", scenario, "--seed", "7", "--entities", str(entities), "--hashes", "run", "40")
            self.assertTrue(r.ok, r.output)
            self.assertEqual(run_hashes(jage.Simulation(scenario, seed=7, entities=entities), 40), cli_step_hashes(r.output), scenario)

    def test_snapshot_restore_and_fork_give_the_cpp_hash_sequence(self) -> None:
        sim = jage.Simulation("ecs-churn", seed=21, entities=700)
        sim.step(15)
        snap = sim.capture()
        with temp_dir("test-sim") as d:
            path = os.path.join(d, "py.jagesnap")
            snap.write(path)
            r = jage.cli.world("restore", path, "--steps", "25", "--hashes")
            self.assertTrue(r.ok, r.output)
        cpp = cli_step_hashes(r.output)
        self.assertEqual(len(cpp), 25)
        for fork in (False, True):
            self.assertEqual(run_hashes(jage.Simulation.from_snapshot(snap, fork=fork), 25), cpp, f"fork={fork}")
            sim.restore(snap, fork=fork)
            self.assertEqual(run_hashes(sim, 25), cpp, f"restore fork={fork}")

    def test_restore_with_a_seed_equals_a_new_run_of_the_snapshot_with_that_seed(self) -> None:
        sim = jage.Simulation("multirate", seed=5, entities=50)
        start = sim.capture()
        sim.step(20)
        sim.restore(start, seed=9)
        built = jage.Simulation.from_snapshot(start, seed=9)
        self.assertEqual(run_hashes(sim, 30), run_hashes(built, 30))
        churn = jage.Simulation("ecs-churn", seed=1, entities=50)
        with self.assertRaises(jage.JageError):
            churn.restore(churn.capture(), seed=2)


class Clock(unittest.TestCase):
    def test_utc_stop_points(self) -> None:
        sim = jage.Simulation(base_hz=100, epoch="2026-10-19T12:00:00Z")
        self.assertEqual(sim.run_until_utc("2026-10-19T12:00:01Z"), 100)
        sim.stop_at(150)
        self.assertEqual(sim.step(500), 50)
        self.assertTrue(sim.paused)
        self.assertEqual(jage.format_utc(sim.now_ns), "2026-10-19T12:00:01.500000000Z")


class Random(unittest.TestCase):
    def test_streams_are_seeded_pure_functions(self) -> None:
        seq = [jage.Rng(42, "ships", 7, 1).next_u64() for _ in range(2)]
        self.assertEqual(seq[0], seq[1])
        a = jage.Rng(1, "noise")
        b = jage.Rng(1, "noise")
        self.assertTrue(np.array_equal(a.normal_array(100), np.array([b.normal() for _ in range(100)])))


class Threads(unittest.TestCase):
    def test_steps_release_the_gil(self) -> None:
        sim = jage.Simulation("ecs-churn", seed=5, entities=20000)
        ticks = 0
        stop = threading.Event()

        def count() -> None:
            nonlocal ticks
            while not stop.is_set():
                ticks += 1

        t = threading.Thread(target=count)
        t.start()
        time.sleep(0.05)
        before = ticks
        sim.step(60)
        during = ticks - before
        stop.set()
        t.join()
        self.assertGreater(during, 1000)

    @unittest.skipUnless(hasattr(os, "fork") and not os.environ.get("JAGE_SANITIZER"), "needs os.fork without a sanitizer")
    def test_a_forked_child_steps_with_its_own_pool(self) -> None:
        sim = jage.Simulation("ecs-churn", seed=3, entities=2000)
        sim.step(2)
        pid = getattr(os, "fork")()  # POSIX only; getattr keeps mypy's Windows stubs quiet
        if pid == 0:
            try:
                sim.step(5)
                os._exit(0)
            except BaseException:  # noqa: BLE001
                os._exit(1)
        deadline = time.monotonic() + 60
        while True:
            done, status = os.waitpid(pid, getattr(os, "WNOHANG"))
            if done:
                break
            if time.monotonic() > deadline:
                os.kill(pid, 9)
                self.fail("the forked child hung stepping")
            time.sleep(0.05)
        self.assertEqual(os.waitstatus_to_exitcode(status), 0)
        sim.step(1)

    def test_engine_calls_from_another_thread_raise(self) -> None:
        sim = jage.Simulation("ecs-churn", seed=5, entities=100)
        errors: list[BaseException] = []

        def other() -> None:
            try:
                sim.step()
            except BaseException as e:  # noqa: BLE001
                errors.append(e)

        t = threading.Thread(target=other)
        t.start()
        t.join()
        self.assertEqual(len(errors), 1)
        self.assertIsInstance(errors[0], jage.ThreadError)


if __name__ == "__main__":
    unittest.main()
