"""Exercise the optional HUD in a generated project and an existing game."""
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


class Hud(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.home = stack.enter_context(temp_dir("jage-hud"))
        self.env = dict(os.environ, HOME=str(self.home), JAGE_USER_CACHE_DIR=str(self.home / "cache"),
                        JAGE_USER_DATA_DIR=str(self.home / "data"), XDG_DATA_HOME=str(self.home), JAGE_BATCH="1")

    def launch(self, *args):
        p = subprocess.run([cli, *args], env=self.env, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True)
        self.assertEqual(p.returncode, 0, p.stdout)
        return p.stdout

    def test_templates(self):
        for template in ("game", "2d"):
            for enabled in (False, True):
                with self.subTest(template=template, enabled=enabled):
                    project = self.home / (template + str(enabled))
                    self.launch("new", "Port", "--folder", project, "--template", template,
                                *(["--framework"] if enabled else []))
                    manifest = json.loads((project / "assets.manifest.json").read_text())
                    paths = [entry["path"] for entry in manifest["entries"]]
                    for ext in ("xml", "uss"):
                        path = "ui/hud/framework." + ext
                        self.assertEqual((project / "assets" / path).exists(), enabled, path)
                        self.assertEqual(paths.count(path), int(enabled))
                    if enabled:
                        self.assertIn("Hud.Open()", (project / "source/Menus.cs").read_text())

    def test_game(self):
        project = self.home / "Harbour"
        portrait = Path(__file__).resolve().parents[2] / "player/tests/fixtures/portrait"
        self.launch("new", "Harbour", "--folder", project, "--template", portrait)
        config = project / "project.json"
        data = json.loads(config.read_text())
        data["settings"]["framework"] = True
        data["settings"]["player"]["product_name"] = self.home.name
        config.write_text(json.dumps(data))
        (project / "source/Game.cs").write_bytes(Path(__file__).with_name("HudGame.cs").read_bytes())
        script = self.home / "input.json"
        script.write_text(json.dumps([{"frame": 4, "gamepad": {"id": 0, "frames": 2, "buttons": ["West"]}}]))
        trace = self.home / "result"
        result = self.launch("play", project, "--headless", "--frames", "30", "--fixed-hz", "60",
                             "--input", script, "--size", "960x600", "--fail-on", "warning", "--json", "--", "--trace", trace)
        self.assertTrue(trace.exists(), result)
        self.assertEqual(trace.read_text(), "ok")


if __name__ == "__main__":
    unittest.main()
