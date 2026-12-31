from __future__ import annotations

import json
import os
import unittest
from typing import Any

import jage
from jage import _jage
from test_surface import public, stub_names
from test_temp import temp_dir

GAME = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "..", "tests", "testgame", "project"))


def key_row(report: dict[str, Any], key: str) -> dict[str, Any]:
    rows = [row for row in report["keys"] if row["key"] == key]
    assert len(rows) == 1, key
    row: dict[str, Any] = rows[0]
    return row


@unittest.skipUnless(hasattr(_jage, "render"), "the build has no renderer (server profile)")
class RenderSettings(unittest.TestCase):
    def setUp(self) -> None:
        self.render: Any = getattr(_jage, "render")

    def test_the_report_is_the_clis_for_the_same_request(self) -> None:
        cli = jage.cli.run("quality", "report", GAME, "--profile", "desktop", "--tier", "low", "--set", "shadows.levels=3", "--set", "render.scale=0.75",
                               "--device-class", "gl31", "--json")
        self.assertTrue(cli.ok, cli.output)
        q = self.render.Quality(GAME, profile="desktop", tier="low", keys={"shadows.levels": 3, "render.scale": "0.75"}, device_class="gl31")
        self.assertEqual(q.report(), json.loads(cli.output))
        self.assertEqual((q.tier, q.tier_source), ("low", q.report()["quality_tier_source"]))
        self.assertEqual(q.get("shadows.levels"), "3")
        self.assertEqual(q.renderer["render_scale"], 0.75)
        self.assertIsNone(q.get("no.such"))

    def test_refusals_are_the_clis(self) -> None:
        cases: list[tuple[tuple[str, ...], dict[str, Any]]] = [
            (("--set", "render.scale=0.4"), {"keys": {"render.scale": 0.4}}),
            (("--set", "no.such=1"), {"keys": {"no.such": 1}}),
            (("--tier", "auto"), {"tier": "auto"}),
            (("--device-class", "gl99"), {"device_class": "gl99"}),
            (("--limit-profile", "no-such-profile"), {"limit_profile": "no-such-profile"}),
        ]
        for args, kw in cases:
            with self.assertLogs("jage", level="ERROR") as logged:
                r = jage.cli.run("quality", "report", *args, "--json")
            self.assertEqual(r.code, 2, args)
            with self.assertRaises(ValueError) as refused:
                self.render.Quality(**kw)
            self.assertTrue(logged.output[-1].endswith(str(refused.exception)), (logged.output, str(refused.exception)))
        q = self.render.Quality(GAME)
        with self.assertLogs("jage", level="ERROR") as logged:
            self.assertEqual(jage.cli.run("quality", "report", "--set", "render.scale=0.4").code, 2)
        for value in (0.4, "0.4"):
            with self.assertRaises(ValueError) as refused:
                q.set("render.scale", value)
            self.assertEqual(str(refused.exception), "quality: invalid state for render.scale; expected 0.5..1")
            self.assertTrue(logged.output[-1].endswith(str(refused.exception)))
        with self.assertRaises(ValueError):
            q.set("shadows.enabled", "yes")
        with self.assertRaises(ValueError) as refused:
            q.lock("no.such")
        self.assertEqual(str(refused.exception), "quality: cannot lock no.such")
        with self.assertRaises(ValueError) as refused:
            q.set_tier("ultra")
        self.assertTrue(str(refused.exception).startswith("quality: unknown tier 'ultra', this profile offers: "))
        with self.assertRaises(jage.JageError):
            q.save()
        with self.assertLogs("jage", level="ERROR"):
            self.assertEqual(jage.cli.run("quality", "report", "/no/such/project").code, 1)
        with self.assertRaises(jage.JageError) as missing:
            self.render.Quality("/no/such/project")
        self.assertTrue(str(missing.exception).startswith("quality report: "))

    def test_the_layers_set_lock_and_save_as_the_player_does(self) -> None:
        with temp_dir("test-render") as d:
            path = os.path.join(d, "graphics.json")
            q = self.render.Quality(GAME, profile="desktop", settings=path)
            q.set("aa.msaa", 2, player=True)
            with open(path, encoding="utf-8") as f:
                self.assertEqual(json.load(f)["keys"], {"aa.msaa": 2})
            cli = jage.cli.run("quality", "report", GAME, "--profile", "desktop", "--settings", path, "--json")
            self.assertEqual(key_row(json.loads(cli.output), "aa.msaa")["source"], "player")
            q.set("aa.msaa", 4)
            self.assertEqual(q.get("aa.msaa"), "2")
            q.lock("aa.msaa")
            self.assertEqual(q.get("aa.msaa"), "4")
            self.assertEqual(key_row(q.report(), "aa.msaa")["source"], "game")
            q.lock("aa.msaa", False)
            q.unset("aa.msaa", player=True)
            self.assertEqual(q.get("aa.msaa"), "4")
            q.unset("aa.msaa")
            q.set_tier("medium")
            self.assertEqual((q.tier, q.report()["tier"]), ("medium", "medium"))
            self.assertIn("high", q.tiers)
            q.save()
            with open(path, encoding="utf-8") as f:
                self.assertEqual(json.load(f)["keys"], {})

    def test_a_player_key_whose_file_cannot_be_written_raises_oserror(self) -> None:
        with temp_dir("test-render-unwritable") as d:
            blocker = os.path.join(d, "blocker")
            with open(blocker, "w", encoding="utf-8") as f:
                f.write("a file where the folder would be")
            path = os.path.join(blocker, "graphics.json")
            q = self.render.Quality(settings=path)
            with self.assertRaises(OSError) as failed:
                q.set("aa.msaa", 2, player=True)
            self.assertEqual(str(failed.exception), "graphics.json: could not write " + path)
            self.assertEqual(q.get("aa.msaa"), "2")
            with self.assertRaises(OSError):
                q.unset("aa.msaa", player=True)
            q.set("aa.msaa", 4)
            with self.assertRaises(ValueError) as unknown:
                q.unset("no.such")
            self.assertEqual(str(unknown.exception), "quality: unknown key no.such")

    def test_a_camera_cut_raises_the_cameras_epoch(self) -> None:
        from jage.render import cut_camera

        camera: Any = getattr(jage.types, "Camera")  # the renderer's component; the server profile's stubs have none
        w = jage.World()
        e = w.create([camera])
        cut_camera(w, e)
        cut_camera(w, e)
        got = w.get(e, camera)
        assert got is not None
        self.assertEqual(got.history_epoch, 2)
        with self.assertRaises(ValueError):
            cut_camera(w, w.create([]))

    def test_the_stub_names_every_member(self) -> None:
        names = stub_names("render.pyi")
        self.assertEqual(public(names[""]), public(dir(self.render)))
        self.assertEqual(public(names["Quality"]), public(dir(self.render.Quality)))


if __name__ == "__main__":
    unittest.main()
