"""A scene authored in the editor, two flights, one opt-in and a normal restart."""
import ctypes
import http.server
import json
import os
import pathlib
import signal
import subprocess
import sys
import threading
import time
import unittest

root = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(root / "tools" / "ci"))
from child_stop import start_child, stop_children  # noqa: E402
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

cli = sys.argv.pop(1)
seconds = int(sys.argv.pop(1))  # one run of the player
received = []


class Receiver(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        received.append((self.path, self.headers["content-type"], json.loads(self.rfile.read(int(self.headers["content-length"])))))
        self.send_response(503 if self.path == "/unavailable" else 201)
        self.send_header("Content-Length", "0")
        self.end_headers()


class HardwareTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = temp_dir("hardware-test")
        cls.home = pathlib.Path(cls.temp.__enter__())
        cls.project = cls.home / "Project"
        cls.env = dict(os.environ, HOME=str(cls.home), XDG_DATA_HOME=str(cls.home), APPDATA=str(cls.home),
                       LOCALAPPDATA=str(cls.home), JAGE_USER_CACHE_DIR=str(cls.home / "cache"),
                       JAGE_USER_DATA_DIR=str(cls.home / "data"), CI="1")
        copy_project(root / "engine/player/tests/fixtures/particles", cls.project)
        cls.receiver = http.server.HTTPServer(("127.0.0.1", 0), Receiver)
        threading.Thread(target=cls.receiver.serve_forever, daemon=True).start()
        cls.settings = cls.project / "project.json"
        doc = json.loads(cls.settings.read_text())
        doc["settings"]["player"].update(product_name="PrivatePlayer", hardware_test_endpoint=
                                       "http://127.0.0.1:%s/v1/hardware-tests" % cls.receiver.server_port)
        doc["profiles"][0]["settings"]["quality"] = {"tiers": ["low", "medium"]}
        cls.settings.write_text(json.dumps(doc))
        cls.scene = cls.project / "scenes/Empty"
        listing = cls.scene / "scene.json"
        scene = json.loads(listing.read_text())
        for order, tag in enumerate(["aaaaad", "aaaaae", "aaaaaf"]):
            station = {"id": tag, "stable": "def1a2120000000%d" % order, "name": "PrivateStation%d" % order,
                       "components": {"Transform": {"position": [order, order % 2, 4]},
                                      "JageHardwareStation": {"order": order, "travel_seconds": 0.05,
                                                              "settle_seconds": 0.03, "hold_seconds": 0 if order == 1 else 0.12}},
                       "children": []}
            scene["objects"].append(tag)
            (cls.scene / "objects" / (tag + ".json")).write_text(json.dumps(station))
        scene["next_id"] = 6
        listing.write_text(json.dumps(scene))
        cls.invoke("assets", "scan", "--project", str(cls.project), check=True)
        cls.play = ["play", str(cls.project), "--offscreen", "--scene", "Empty", "--size", "320x180", "--no-splash", "--json"]
        cls.first = cls.invoke(*cls.play, "--hardware-test")
        if "no native graphics device" in cls.first.stderr + cls.first.stdout:
            cls.tearDownClass()
            raise unittest.SkipTest("no native graphics device")
        cls.posts_before = len(received)
        cls.saved = next(cls.home.rglob("graphics.json"), None)
        cls.graphics = json.loads(cls.saved.read_text()) if cls.saved else {}

    @classmethod
    def tearDownClass(cls):
        cls.receiver.shutdown()
        cls.receiver.server_close()
        cls.temp.__exit__(None, None, None)

    @classmethod
    def invoke(cls, *args, **kwargs):
        return subprocess.run([cli, *args], env=cls.env, capture_output=True, text=True, timeout=seconds, **kwargs)

    def answer(self, result):
        self.assertEqual(result.returncode, 0, (result.stdout[-700:], result.stderr[-900:]))
        return json.loads(result.stdout)

    def fly(self, script, saved):
        # A flight uses wall time: play runs until it has written its report, then a termination request ends it with exit 0.
        args = [cli, *self.play, "--auto-tier", "--input", str(script)]
        if os.name == "nt" and not ctypes.windll.kernel32.GetConsoleCP():
            ctypes.windll.kernel32.AllocConsole()  # CTRL_BREAK reaches only a process group on the caller's console
        # files, not pipes: nobody drains a pipe while the flight runs, and a full one would stop the player
        with open(self.home / "flight.out", "w+b") as out, open(self.home / "flight.err", "w+b") as err:
            with start_child(args, env=self.env, stdout=out, stderr=err) as player:
                try:
                    deadline = time.monotonic() + seconds
                    while player.poll() is None and not saved.exists() and time.monotonic() < deadline:
                        time.sleep(0.02)
                    if player.poll() is None:
                        if os.name == "nt":
                            player.send_signal(signal.CTRL_BREAK_EVENT)
                        else:
                            os.killpg(player.pid, signal.SIGTERM)
                    player.wait(timeout=30)
                finally:
                    stop_children([player])
            out.seek(0)
            err.seek(0)
            result = subprocess.CompletedProcess(args, player.returncode, out.read().decode("utf-8", "replace"), err.read().decode("utf-8", "replace"))
        self.assertTrue(saved.exists(), ("the flight wrote no report", result.stdout[-700:], result.stderr[-900:]))
        return self.answer(result)

    def report(self):
        return self.answer(self.first)["hardware_test"]

    def test_flight_and_holds(self):
        tiers = self.report()["tiers"]
        self.assertEqual([t["tier"] for t in tiers], ["low", "medium"])
        for t in tiers:
            self.assertEqual(len(t["stations"]), 2)
            self.assertGreater(t["travel_frames"], 0)
            self.assertEqual(sum(s["frames"] for s in t["stations"]), t["cpu"]["frames"])

    def test_timings(self):
        self.assertGreater(self.report()["startup_ms"], 0)
        for t in self.report()["tiers"]:
            for clock in ("cpu", "gpu"):
                values = t[clock]
                if clock == "gpu" and values["frames"] == 0 and sys.platform != "darwin":
                    self.assertIsNone(values["p50_ms"])
                    continue
                self.assertGreater(values["frames"], 0)
                self.assertGreater(values["p50_ms"], 0)
                self.assertLessEqual(values["p50_ms"], values["p95_ms"])
                self.assertLessEqual(values["p95_ms"], values["p99_ms"])
            if sys.platform == "darwin":
                self.assertEqual(t["gpu"]["frames"], t["cpu"]["frames"])
            self.assertGreaterEqual(t["hitches"], 0)
            self.assertGreater(t["peak_bytes"], 0)
            self.assertGreater(t["load_ms"], 0)

    def test_machine(self):
        facts = self.report()["machine"]
        self.assertEqual(set(facts), {"cpu", "cores", "gpu", "driver", "ram_bytes", "os", "width", "height", "refresh_hz"})
        self.assertGreater(facts["ram_bytes"], 0)
        self.assertTrue(facts["cpu"] and facts["os"] and facts["gpu"])
        self.assertNotIn("Private", json.dumps(self.report()))
        self.assertNotIn(str(self.home), json.dumps(self.report()))

    def test_recommendation(self):
        report = self.report()
        for tier in report["tiers"]:
            self.assertIn(tier["verdict"], ["pass", "slow"])
        choice = report["recommended"]
        self.assertEqual(self.graphics["recommended_tier"], choice)
        self.saved.write_text(json.dumps(self.graphics))
        self.assertEqual(self.answer(self.invoke(*self.play, "--frames", "2"))["quality_tier"], choice)
        self.assertEqual(self.answer(self.invoke(*self.play, "--frames", "2", "--tier", "low"))["quality_tier"], "low")

    def test_store_and_consent(self):
        self.assertEqual(self.posts_before, 0)
        self.report()
        result = self.answer(self.invoke(*self.play, "--hardware-test", "--hardware-test-consent"))
        path, = self.home.rglob("hardware-test.json")
        self.assertEqual(json.loads(path.read_text()), result["hardware_test"])
        self.assertEqual(received[-1:], [("/v1/hardware-tests", "application/json", result["hardware_test"])])

    def test_upload_failure_and_missing_endpoint(self):
        original = self.settings.read_text()
        self.addCleanup(self.settings.write_text, original)
        doc = json.loads(original)
        player = doc["settings"]["player"]
        player["hardware_test_endpoint"] = "http://127.0.0.1:%s/unavailable" % self.receiver.server_port
        before = len(received)
        for endpoint in [True, False]:
            if not endpoint:
                del player["hardware_test_endpoint"]
            self.settings.write_text(json.dumps(doc))
            result = self.answer(self.invoke(*self.play, "--hardware-test", "--hardware-test-consent"))
            path, = self.home.rglob("hardware-test.json")
            self.assertEqual(json.loads(path.read_text()), result["hardware_test"])
            self.assertEqual(len(received), before + 1)
            self.assertEqual(received[-1][0], "/unavailable")

    def test_menu_during_the_first_start_keeps_gpu_times_for_every_tier(self):
        self.saved.unlink()  # a fresh start, still in its ten warm-up frames when Enter starts the flight
        saved, = self.home.rglob("hardware-test.json")
        saved.unlink()
        script = self.home / "menu.json"
        script.write_text(json.dumps([{"frame": 3, "key": "F8"}, {"frame": 5, "key": "Enter"}]))
        before = len(received)
        result = self.fly(script, saved)
        self.assertIn("hardware_test", result)
        self.assertEqual(json.loads(saved.read_text()), result["hardware_test"])
        self.assertEqual([t["tier"] for t in result["hardware_test"]["tiers"]], ["low", "medium"])
        for tier, direct in zip(result["hardware_test"]["tiers"], self.report()["tiers"]):
            if sys.platform == "darwin" or direct["gpu"]["frames"]:
                print("F8 during first start", tier["tier"], tier["gpu"])
                with self.subTest(tier=tier["tier"]):
                    self.assertGreater(tier["gpu"]["frames"], 0)
                    self.assertGreater(tier["gpu"]["p50_ms"], 0)
        self.assertEqual(len(received), before)

    def test_invalid(self):
        self.assertIn("--hardware-test requires", self.invoke(*self.play, "--hardware-test", "--headless").stdout)
        self.assertNotEqual(self.invoke(*self.play, "--hardware-test-consent", "--frames", "2").returncode, 0)
        missing = self.invoke(*self.play, "--scene", "Main", "--hardware-test")
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn("JageHardwareStation", missing.stdout + missing.stderr)

    def test_editor(self):
        args = ["--project", str(self.project), "--scene", "Main"]
        made = self.answer(self.invoke("edit", "object.create", *args, "kind=hardware-station", "position=[3,4,5]"))
        tag = made["created"]
        changed = self.invoke("edit", "property.set", *args, "id=" + tag, "type=JageHardwareStation", "field=hold_seconds", "value=2.5")
        self.assertEqual(changed.returncode, 0, changed.stdout)
        saved = json.loads((self.project / "scenes/Main/objects" / (tag + ".json")).read_text())
        self.assertEqual(saved["components"]["JageHardwareStation"]["hold_seconds"], 2.5)
        self.assertEqual(saved["components"]["Transform"]["position"], [3, 4, 5])
        listing = self.invoke("mcp", "--project", str(self.project),
                              input='{"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}}\n')
        tools = {t["name"]: t for t in self.answer(listing)["result"]["tools"]}
        self.assertIn("hardware-station", tools["object.create"]["inputSchema"]["properties"]["kind"]["description"])
        self.assertIn("property.set", tools)


if __name__ == "__main__":
    unittest.main()
