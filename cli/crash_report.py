"""cli.crash_report: a command that faults leaves one report in the engine's data folder of the person who ran it, a built game one in its own
(manual 04, "Crash reports").

Usage: crash_report.py <jage> <platform>. A small game writes lines of its own and faults in native code at a frame: in `jage play`, headless, and built."""
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import unittest

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "tools/ci"))
from graphics_device import device_declared, no_device  # noqa: E402
from test_temp import temp_dir  # noqa: E402

jage, platform = Path(sys.argv.pop(1)).resolve(), sys.argv.pop(1)
# the ending a fault has without a report
fault_endings = (0xC0000005,) if os.name == "nt" else (-signal.SIGSEGV, -signal.SIGBUS)
game = """
using System;
using Jage;
[assembly: Game(typeof(CrashGame))]
public sealed class CrashGame : IGame
{
    public void Setup(GameSetup game)
    {
        Log.Emit(1, "renderer", "the seventh gate is open");
        Log.Emit(3, "gameplay", "the eighth gate is shut");
    }
}
"""


def make_game(home):
    project = home / "Moon Base"
    (project / "scenes/main").mkdir(parents=True)
    (project / "scenes/main/scene.json").write_text('{"format":"jage-scene","version":1,"name":"main","entities":[]}')
    (project / "project.json").write_text(json.dumps({
        "format": "jage-project", "version": 1, "name": "CrashGame",
        "documents": [{"name": "main", "kind": "scene", "path": "scenes/main", "boot": True, "persistent": False}],
        "settings": {"default_licence": "proprietary"}, "profiles": [{"name": "desktop", "settings": {}}]}))
    (project / "source").mkdir()
    (project / "source/CrashGame.csproj").write_text('<Project Sdk="Microsoft.NET.Sdk"><Import Project="$(JageCSharpDir)Jage.Game.targets" /></Project>')
    (project / "source/CrashGame.cs").write_text(game)
    env = dict(os.environ, HOME=str(home), JAGE_USER_DATA_DIR=str(home / "data"), JAGE_USER_CACHE_DIR=os.environ.get("JAGE_USER_CACHE_DIR", str(home / "cache")), JAGE_BATCH="1", CI="1")
    env.pop("JAGE_PLAYER_NATIVE_FAULT", None)
    return project, env


class CrashReport(unittest.TestCase):
    def check(self, report, home, head, project):
        text = report.read_text(encoding="utf-8")
        lines = text.splitlines()
        self.assertEqual(lines[:4], ["jage-crash 2", *head], text)
        self.assertIn("project " + project, lines)
        self.assertIn("reason fault", lines)
        self.assertGreater(sum(line.startswith("frame ") for line in lines), 2, text)
        left = next(int(line.split()[1]) for line in lines if line.startswith("log-left-out "))
        self.assertGreaterEqual(left, 2, text)
        for secret in (str(home), str(home.parent), home.name, "gate is", str(Path.home())):
            self.assertNotIn(secret, text)
        print(text)

    def read(self, env, home, *args):
        result = subprocess.run([jage, "crash", *args, "--json"], env=env, cwd=home, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])
        return json.loads(result.stdout)

    def test_a_faulting_play_leaves_one_report_without_paths_or_the_games_lines(self):
        with temp_dir("crash-report") as folder:
            home = Path(folder).resolve()
            project, env = make_game(home)
            data = home / "data"

            def play(**more):
                return subprocess.run([jage, "play", project, "--headless", "--frames", "30", "--fixed-hz", "60"], env=dict(env, **more), cwd=home,
                                      capture_output=True, text=True, errors="replace", timeout=600)

            result = play()
            self.assertEqual(result.returncode, 0, (result.stdout + result.stderr)[-3000:])
            self.assertEqual([str(p) for p in home.rglob("crashes")], [])
            result = play(JAGE_PLAYER_NATIVE_FAULT="5")
            self.assertIn(result.returncode, fault_endings, (result.stdout + result.stderr)[-3000:])
            reports = [p for p in home.rglob("crashes/*")]
            self.assertEqual(len(reports), 1, reports)
            self.assertTrue(reports[0].is_relative_to(data) and reports[0].name.endswith(".new.txt"), reports[0])
            self.check(reports[0], home, ["role command", "command play", "build -"], "Moon Base")
            shown = self.read(env, home, "show", "last")
            self.assertEqual((shown["name"], shown["project"], shown["reason"]), (reports[0].name, "Moon Base", "fault"))
            named = [f["function"] for f in shown["stack"] if "function" in f]
            if platform != "windows":  # there the names are in a PDB, which jage crash show --symbols takes
                self.assertTrue(any("deliberate_native_fault" in n for n in named), shown["stack"])
            self.assertEqual([r["name"] for r in self.read(env, home, "list")["reports"]], [reports[0].name])
            self.assertTrue(reports[0].exists())  # reading names nothing as seen
            # a run in front of a person was stopped: this start copies the end of its log, whose lines are the game's too
            log, = home.rglob("player.log")
            marker = log.with_name("crashes") / "game-77-1700000000000.running"
            marker.parent.mkdir(exist_ok=True)
            marker.write_text("jage-run 1\nrole game\n", encoding="utf-8")
            log.write_text("the ninth gate is wide\n", encoding="utf-8")
            result = play(JAGE_PLAYER_NATIVE_FAULT="5")
            self.assertIn(result.returncode, fault_endings, (result.stdout + result.stderr)[-3000:])
            self.assertIn("the ninth gate is wide", log.read_text(encoding="utf-8", errors="replace"))
            second, = set(data.rglob("crashes/*-command-*")) - {reports[0]}
            self.check(second, home, ["role command", "command play", "build -"], "Moon Base")
            # player.crash_records off: the command's own record is off with the game's
            reports = sorted(home.rglob("crashes/*"))
            settings = json.loads((project / "project.json").read_text(encoding="utf-8"))
            settings["settings"]["player"] = {"crash_records": False}
            (project / "project.json").write_text(json.dumps(settings), encoding="utf-8")
            result = play(JAGE_PLAYER_NATIVE_FAULT="5")
            self.assertIn(result.returncode, fault_endings, (result.stdout + result.stderr)[-3000:])
            self.assertEqual(sorted(home.rglob("crashes/*")), reports)

    def test_a_built_game_leaves_its_report_beside_its_log_and_its_next_start_names_it(self):
        with temp_dir("crash-built") as folder:
            home = Path(folder).resolve()
            project, env = make_game(home)
            out = home / "built"
            result = subprocess.run([jage, "build", project, "--platform", platform, "--out", out, "--lock-wait", "600", "--development", "--coreclr"],
                                    env=env, cwd=home, capture_output=True, text=True, errors="replace", timeout=1200)
            output = result.stdout + result.stderr
            if result.returncode and no_device(output):
                self.assertFalse(device_declared(), f"a graphics device is declared on this machine and none was made: {output[-2000:]}")
                self.skipTest("no graphics device: the built game is not checked")
            self.assertEqual(result.returncode, 0, output[-3000:])
            app = next(out.glob("*.app"), None)
            program = app / "Contents/MacOS" / app.stem if app else next(p for p in (out / "jage-player.exe", out / "jage-player", *out.glob("*.exe")) if p.exists())

            def run(**more):
                return subprocess.run([program, "--headless", "--batch-mode", "--frames", "30", "--fixed-hz", "60"], env=dict(env, **more), cwd=home,
                                      capture_output=True, text=True, errors="replace", timeout=300)

            result = run(JAGE_PLAYER_NATIVE_FAULT="5")
            self.assertIn(result.returncode, fault_endings, (result.stdout + result.stderr)[-3000:])
            report, = home.rglob("crashes/*")
            log = report.parent.with_name("player.log")
            self.assertTrue(log.is_file(), report)
            build = json.loads(next(out.rglob("manifest.json")).read_text(encoding="utf-8"))["identity"]["build"]
            self.check(report, home, ["role game", "command -", "build " + build], "CrashGame")
            listed = self.read(env, home, "list", "--game", "CrashGame")["reports"]
            self.assertEqual([(r["name"], r["build"]) for r in listed], [(report.name, build)])
            shown = self.read(env, home, "show", "last", "--game", "CrashGame", "--symbols", str(out))
            if platform != "windows":
                self.assertTrue(any("deliberate_native_fault" in f.get("function", "") for f in shown["stack"]), shown["stack"])
            result = run()
            self.assertEqual(result.returncode, 0, (result.stdout + result.stderr)[-3000:])
            self.assertIn("closed unexpectedly last time. Record: ", log.read_text(encoding="utf-8", errors="replace"))
            self.assertEqual(list(home.rglob("crashes/*")), [report])  # named once a window has shown it


if __name__ == "__main__":
    unittest.main()
