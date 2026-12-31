from __future__ import annotations

import unittest

import jage
from jage.types import DeterminismBody
from test_temp import temp_dir


class Record(unittest.TestCase):
    def test_a_python_recording_replays_with_its_hashes_in_python_and_cpp(self) -> None:
        sim = jage.Simulation("ecs-churn", seed=9, entities=500)
        rec = jage.Recorder.start(sim, keyframe_every=20)
        hashes: dict[int, int] = {}
        for k in range(60):
            if k % 10 == 0:
                jage.record_input(sim.world, {"op": "create", "components": {"DeterminismBody": {"position": [float(k), 0.0, 0.0]}}})
            sim.step()
            hashes[sim.step_count] = sim.hash()
        recording = rec.finish()
        self.assertEqual(recording.keyframes, [0, 20, 40, 60])
        with temp_dir("test-record") as d:
            recording.write(str(d))
            verify = jage.cli.run("run", "verify", str(d))
            self.assertTrue(verify.ok, verify.output)
        replay = jage.Replay(recording)
        replayed = replay.simulation()
        self.assertTrue(replay.seek(45))
        self.assertEqual(replayed.hash(), hashes[45])
        self.assertEqual(replay.run_to_end(), 15)
        self.assertFalse(replay.diverged)
        self.assertEqual(replayed.hash(), hashes[60])
        self.assertEqual(replayed.world.view(DeterminismBody).rows, sim.world.view(DeterminismBody).rows)

    def test_closing_the_simulation_ends_its_observer(self) -> None:
        sim = jage.Simulation("ecs-churn", seed=4, entities=50)
        rec = jage.Recorder.start(sim)
        sim.close()
        self.assertFalse(rec.recording)
        with self.assertRaises(jage.JageError):
            rec.finish()


if __name__ == "__main__":
    unittest.main()
