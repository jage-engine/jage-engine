"""Standard rows in an opted-in project and a headless game."""
from contextlib import ExitStack
import json
import os
from pathlib import Path
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv.pop(1)).resolve()


class Standard(unittest.TestCase):
    def run_cli(self, *args):
        p = subprocess.run([cli, *args], env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.assertEqual(p.returncode, 0, f"{args}\n{p.stdout}\n{p.stderr}")
        return p.stdout

    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        home = stack.enter_context(temp_dir("jage-standard"))
        self.env = dict(os.environ, HOME=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"),
                        JAGE_USER_DATA_DIR=str(home / "data"), XDG_DATA_HOME=str(home), JAGE_BATCH="1")
        self.project = home / "Harbour"
        self.run_cli("new", "Harbour", "--folder", self.project, "--template", "game")
        config = self.project / "project.json"
        data = json.loads(config.read_text(encoding="utf-8"))
        settings = data["settings"]
        settings["framework"] = True
        settings["player"]["product_name"] = home.name
        settings.setdefault("quality", {})["tiers"] = {"harbour": {"base": "low", "shadows.enabled": False}}
        config.write_text(json.dumps(data), encoding="utf-8")
        folder = self.project / "assets/settings"
        folder.mkdir(exist_ok=True)
        self.file = folder / "settings.json"
        self.file.write_text(json.dumps(dict(format="jage-settings", version=1, settings=[],
            quality_keys=["shadows.enabled", "shaders.profile"], standard={"audio.volume.music": {"order": 31}})), encoding="utf-8")
        (folder / "main.mixer.json").write_text(json.dumps(dict(buses=[dict(id="music"), dict(id="voice")])), encoding="utf-8")

    def settings(self, *args):
        return json.loads(self.run_cli("settings", *args, "--project", self.project, "--json"))

    def test_audio(self):
        rows = {r["key"]: r for r in self.settings("list")}
        self.assertEqual(rows["audio.volume.music"]["order"], 31)
        self.assertEqual(rows["audio.volume.music"]["step"], 5)
        self.assertIn("audio.mute.voice", rows)
        self.assertNotIn("audio.volume.effects", rows)

    def test_graphics(self):
        self.assertEqual(self.settings("get", "graphics.shaders.profile")["apply"], "restart")
        tier = self.settings("get", "graphics.tier")
        self.assertIn("harbour", [v["value"] for v in tier["choices"]])
        self.settings("set", "graphics.tier", "harbour")
        self.assertEqual(self.settings("get", "graphics.tier")["value"], "harbour")
        self.settings("set", "graphics.shadows.enabled", "true")
        self.assertTrue(self.settings("get", "graphics.shadows.enabled")["value"])
        self.settings("reset", "graphics.tier")
        self.assertEqual(self.settings("get", "graphics.tier")["value"], tier["default"])

    def test_a_measured_tier_outlives_a_change_without_a_game(self):
        """A setting changed or reset with no game running dropped what the first start's check had saved."""
        self.settings("set", "graphics.tier", "harbour")
        [file] = Path(self.env["JAGE_USER_DATA_DIR"]).rglob("graphics.json")
        measured = dict(recommended_tier="low", recommended_measure=3, recommended_scale=0.75, recommended_size="kept",
                        recommended_pixels=2073600, recommended_ms=21.5)
        saved = json.loads(file.read_text(encoding="utf-8"))
        file.write_text(json.dumps(dict(saved, profile="desktop", **measured)), encoding="utf-8")
        for change in (("set", "graphics.shadows.enabled", "true"), ("reset", "graphics.tier")):
            self.settings(*change)
            left = json.loads(file.read_text(encoding="utf-8"))
            self.assertEqual({k: v for k, v in left.items() if k.startswith("recommended_")}, measured, change)
            self.assertEqual(left["profile"], "desktop")
            self.assertIn("shadows.enabled", left["keys"])
        self.assertNotIn("tier", left)

    def test_platform_rows(self):
        rows = {r["key"]: r for r in self.settings("list", "--profile", "phone") if r["visible"]}
        self.assertNotIn("display.vsync", rows)
        self.assertNotIn("display.mode", rows)
        self.assertNotIn("display.resolution", rows)
        self.assertNotIn("unlimited", [c["value"] for c in rows["display.frame_rate"]["choices"]])
        self.assertIn("controls.invert_y", rows)

    def test_accessibility(self):
        data = json.loads(self.file.read_text(encoding="utf-8"))
        data.update(signals=[dict(id="danger", label="Danger", color="#abcd12")],
                    timing=[dict(id="row", label="Row", mash=True, hold=True)],
                    difficulty=[dict(id="calm", label="Calm", description="No storms"),
                                dict(id="rough", label="Rough", description="Daily storms")])
        self.file.write_text(json.dumps(data), encoding="utf-8")
        for path in (self.project / "source").glob("*.cs"):
            path.unlink()
        (self.project / "source/Game.cs").write_bytes(Path(__file__).with_name("AccessibleGame.cs").read_bytes())
        self.run_cli("script", "build", self.project)
        self.settings("set", "accessibility.text_size", "175")
        self.settings("set", "game.difficulty", "rough")
        self.run_cli("play", self.project, "--headless", "--frames", "2", "--fixed-hz", "60", "--fail-on", "error")
        self.assertEqual(self.settings("get", "accessibility.signal.danger")["value"], "sky")

    def test_startup(self):
        self.settings("set", "audio.volume.music", "65")
        self.settings("set", "display.vsync", "off")
        self.settings("set", "display.frame_rate", "120")
        self.settings("set", "controls.invert_y", "true")
        for path in (self.project / "source").glob("*.cs"):
            path.unlink()
        (self.project / "source/Game.cs").write_bytes(Path(__file__).with_name("StandardGame.cs").read_bytes())
        self.run_cli("script", "build", self.project)
        p = subprocess.run([cli, "play", self.project, "--headless", "--frames", "2", "--fixed-hz", "60", "--fail-on", "error"],
                           env=self.env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        self.assertEqual(p.returncode, 0, p.stdout)
        # a handle fetched before the tier changed names the new tier's default
        self.assertIn("shadows by default: True, then False", p.stdout)


if __name__ == "__main__":
    unittest.main()
