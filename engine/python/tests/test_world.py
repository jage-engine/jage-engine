from __future__ import annotations

import gc
import unittest
from typing import Any

import numpy as np
import numpy.typing as npt

import jage
from jage.types import DeterminismBody, DeterminismLife, DeterminismMark

Body = DeterminismBody


def address(a: npt.NDArray[Any]) -> int:
    return int(np.ndarray.view(a, np.ndarray).__array_interface__["data"][0])


def filled_world(n: int) -> tuple[jage.World, list[int]]:
    w = jage.World()
    ids = [int(e) for e in w.create([Body, DeterminismLife], count=n)]
    for i, e in enumerate(ids):
        w.set(e, Body(position=jage.Vec3(float(i), 0, 0)))
    return w, ids


class Components(unittest.TestCase):
    def test_get_set_and_command_buffers(self) -> None:
        w = jage.World()
        e = w.create([Body])
        w.set(e, Body(position=jage.Vec3(1, 2, 3)))
        got = w.get(e, Body)
        assert got is not None
        self.assertEqual(tuple(got.position), (1.0, 2.0, 3.0))
        p = w.commands.create([Body])
        w.commands.set(p, Body(position=jage.Vec3(7, 0, 0)))
        w.commands.add(p, DeterminismMark)
        self.assertEqual(w.entity_count, 1)
        w.playback()
        self.assertEqual(w.entity_count, 2)
        w.destroy(e)
        self.assertFalse(w.alive(e))


class Views(unittest.TestCase):
    def test_arrays_are_chunk_memory(self) -> None:
        w, _ = filled_world(5000)
        b = w.view(Body).blocks[0]
        x = b.field(Body, "position.x")
        self.assertEqual(address(x), b.address(Body))
        self.assertGreaterEqual(address(x), b.pin.address)
        flat = np.concatenate([x[i, : b.counts[i]] for i in range(b.chunks)])
        self.assertTrue(np.array_equal(flat, np.arange(5000, dtype=np.float32)))

    def test_write_views_stamp_the_change_version_and_read_views_refuse_writes(self) -> None:
        w, ids = filled_world(10)
        w.advance_tick()
        read = w.view(Body).field(Body, "position.x")
        with self.assertRaises(ValueError):
            read[0, 0] = 1.0
        v = w.view(Body, write=Body)
        self.assertEqual(int(v.blocks[0].versions(Body)[0]), w.tick)
        v.field(Body, "position.x")[0, :10] += 100.0
        got = w.get(ids[3], Body)
        assert got is not None
        self.assertEqual(got.position.x, 103.0)

    def test_views_end_at_the_step_boundary(self) -> None:
        for action in ("step", "structural", "close", "destroyed"):
            sim = jage.Simulation("ecs-churn", seed=1, entities=200)
            v = sim.world.view(Body)
            a = v.arrays(Body)[0]
            if action == "step":
                sim.step()
            elif action == "structural":
                sim.world.create([Body])
            elif action == "close":
                sim.close()
            else:
                del sim
                gc.collect()
            self.assertFalse(v.valid, action)
            with self.assertRaises(jage.StaleViewError, msg=action):
                _ = a[0]

    def test_a_write_that_moves_a_forked_chunk_ends_the_views(self) -> None:
        w, ids = filled_world(3000)
        f = jage.World()
        f.fork(w.capture())
        self.assertGreater(f.memory()["shared_chunks"], 0)
        self.assertEqual(f.memory()["slab_committed_bytes"], 0)
        v = f.view(Body)
        f.set(ids[0], Body(position=jage.Vec3(-1, 0, 0)))
        self.assertFalse(v.valid)
        self.assertEqual(f.memory()["slab_committed_bytes"], 16384)
        self.assertEqual(float(f.view(Body).arrays(Body)[0]["position"]["x"][0, 0]), -1.0)

    def test_stale_memory_is_never_freed_while_an_array_refers_to_it(self) -> None:
        w, _ = filled_world(2000)
        plain = np.ndarray.view(w.view(Body).field(Body, "position.x"), np.ndarray)
        first = float(plain[0, 0])
        w.create([Body], count=50000)
        self.assertEqual(float(plain[0, 0]), first)
        del w
        gc.collect()
        self.assertEqual(float(plain[0, 0]), first)


if __name__ == "__main__":
    unittest.main()
