"""Private player profile, no real dialog, loopback only."""
from contextlib import ExitStack
from datetime import datetime, timedelta, timezone
import http.server
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import threading
import unittest
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
import hung_child
from graphics_device import device_declared, no_device
from test_temp import temp_dir

cli = str(Path(sys.argv.pop(1)).resolve())


class ReusableHTTPServer(http.server.HTTPServer):
    allow_reuse_address = True


class Receiver(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.posts.append((self.headers["Authorization"], self.headers["X-SF-Telemetry-Schema"], body))
        committed = getattr(self.server, "committed", None)
        if committed is not None and (self.server.drop_reply_count > 0 or 200 <= self.server.code < 300):
            for kind in ("crashes", "events"):
                for item in body.get(kind, []):
                    item_id = item.get("id", "")
                    if item_id in committed:
                        self.server.duplicate_ids += 1
                    else:
                        committed[item_id] = item
        if self.server.drop_reply_count > 0:
            self.server.drop_reply_count -= 1
            self.close_connection = True
            try:
                self.connection.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            self.connection.close()
            return
        self.send_response(self.server.code)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *args):
        pass


class Privacy(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.home = Path(stack.enter_context(temp_dir("jage-privacy")))
        self.receiver = stack.enter_context(ReusableHTTPServer(("127.0.0.1", 0), Receiver))
        self.receiver.code = 201
        self.receiver.drop_reply_count = 0
        self.receiver.committed = {}
        self.receiver.duplicate_ids = 0
        self.posts = self.receiver.posts = []
        threading.Thread(target=self.receiver.serve_forever, args=(0.05,), daemon=True).start()
        self.addCleanup(self.receiver.shutdown)
        self.env = dict(os.environ, HOME=str(self.home), JAGE_USER_CACHE_DIR=str(self.home / "cache"),
                        JAGE_USER_DATA_DIR=str(self.home / "data"), USERPROFILE=str(self.home), APPDATA=str(self.home),
                        LOCALAPPDATA=str(self.home), XDG_DATA_HOME=str(self.home), XDG_CACHE_HOME=str(self.home),
                        CI="1", JAGE_BATCH="1")
        self.project = self.home / "sample"
        (self.project / "scenes/main").mkdir(parents=True)
        (self.project / "scenes/main/scene.json").write_text('{"format":"jage-scene","version":1,"name":"main","entities":[]}')
        self.config = dict(endpoint=f"http://127.0.0.1:{self.receiver.server_port}/batch", apiKey="public-ingest",
                           selfHostedEu=True, privacyVersion=1, captureErrors=True,
                           controller="Example Games", privacyContact="privacy@example.invalid")
        self.settings = dict(default_licence="proprietary")
        self.configure()

    def configure(self):
        (self.project / "project.json").write_text(json.dumps({
            "format": "jage-project", "version": 1, "name": "PrivacyGame",
            "documents": [{"name": "main", "kind": "scene", "path": "scenes/main", "boot": True, "persistent": False}],
            "settings": self.settings, "profiles": [{"name": "desktop", "settings": {}}]}))

    def managed(self):
        self.settings.update(framework=True, telemetry=self.config)
        self.configure()
        assets = self.project / "assets/ui"
        assets.mkdir(parents=True)
        (assets / "welcome.xml").write_text('<UI><Button name="play" text="Play"/></UI>')
        self.invoke("assets", "scan", "--project", self.project)
        folder = self.project / "source"
        folder.mkdir()
        (folder / "PrivacyGame.csproj").write_text(
            '<Project Sdk="Microsoft.NET.Sdk"><Import Project="$(JageCSharpDir)Jage.Game.targets" /></Project>')
        shutil.copy(Path(__file__).with_name("PrivacyGame.cs"), folder)

    def invoke(self, *args, code=0, render=False):
        proc = hung_child.run([cli, *args], 150, env=self.env, cwd=self.home)
        output = proc.stdout + proc.stderr
        if render and no_device(output) and not device_declared():
            print(f"no graphics device: framework.privacy {self._testMethodName} is not checked", flush=True)
            self.skipTest("no graphics device")
        self.assertEqual(proc.returncode, code, output[-2400:])
        return output

    def play(self, mode, *args, code=0, render=False):
        self.env["JAGE_TEST_MODE"] = mode
        flags = ["--offscreen", "--size", "800x640", "--no-splash"] if render else ["--headless"]
        return self.invoke("play", self.project, *flags, "--fixed-hz", "60", "--frames", "1200" if mode == "ui" else "12", *args, code=code, render=render)

    def log(self):
        return next(self.home.rglob("player.log"))

    def interrupted(self, log):
        """What a run in front of a person leaves when it is stopped from outside."""
        folder = log.with_name("crashes")
        folder.mkdir(exist_ok=True)
        marker = folder / "game-77-1700000000000.running"
        marker.write_text("cut")
        return marker

    def noticed(self):
        """What a window does once it has shown the notice."""
        report, = self.log().with_name("crashes").iterdir()
        report.rename(report.with_name(report.name.replace(".new.txt", ".txt")))

    def test_native_fatal_without_framework(self):
        for kind, key, code in (("steam-2", "SF-PI-2", 10), ("gpu", "SF-RQ-1", 20),
                                ("other", "SF-XX-1", 1), ("not-owned", "SF-EN-1", 11),
                                ("relaunch-loop", "SF-RL-2", 12), ("content", "SF-CT-1", 30),
                                ("refused", "SF-RF-1", 50), ("watchdog", "SF-WD-1", 60)):
            with self.subTest(kind=kind):
                output = self.play("", "-simulate-fatal=" + kind + ":probe", code=code)
                for text in (key, "probe", "Error code", "Fehlercode", "player.log"):
                    self.assertIn(text, output)
                    self.assertIn(text, self.log().read_text(errors="replace"))
        self.assertNotIn("Fehlercode", self.play("", "-simulate-fatal=relaunch"))

    def test_simulation_report_matches_exit(self):
        for kind, code in (("unexpected", 70), ("invalid", 2)):
            with self.subTest(kind=kind):
                output = self.play("", "--json", "-simulate-fatal=" + kind, code=code)
                report, _ = json.JSONDecoder().raw_decode(output)
                self.assertEqual(report["exit_code"], code)
                if code == 2:
                    self.assertIn("invalid simulated failure", output)

    def test_in_game_fatal_without_framework(self):
        output = self.play("", "-simulate-fatal=storage", "-simulate-fatal-after=0.04", code=40, render=True)
        self.assertIn("SF-ST-1", output)
        self.assertIn("jage-fatal-dialog", self.log().read_text())

    def test_local_bundle(self):
        self.play("")
        log = self.log()
        log.write_text("Helpful line\nuser=PrivateName 127.0.0.1 abc@invalid.example 76561191234567890 [U:1:123]\n")
        (log.parent / "player-prev.log").write_text("x" * (8 * 1024 * 1024) + "\nprevious /Users/PrivateName/saves\n")
        crashes = log.with_name("crashes")
        crashes.mkdir()
        report = ("jage-crash 2\nrole game\ncommand -\nbuild -\nengine 1\nplatform x\nproject Harbour\nprocess {} 1700000000000\ntime 1700000100\n"
                  "reason unknown\nmemory 1 1\nlog-left-out 0\nend\n")
        for name, text in (("20261224T073105Z-game-7.txt", report.format(7)), ("20261223T073105Z-game-6.txt", report.format(6)), ("20261224T083105Z-game-8.new.txt", "PrivateName")):
            (crashes / name).write_bytes(text.encode())
        for _ in range(2):
            self.invoke("support", "--log", log, "--out", self.home)
        bundles = list(self.home.glob("*-support-*.zip"))
        self.assertEqual(len(bundles), 2)
        with zipfile.ZipFile(bundles[0]) as z:
            self.assertEqual(set(z.namelist()), {"Player.log", "Player-prev.log", "crash-report.txt", "support-info.json"})
            # the newest report that reads, and its name beside the build
            self.assertEqual(z.read("crash-report.txt").decode(), report.format(7))
            self.assertEqual(json.loads(z.read("support-info.json"))["crashReport"], "20261224T073105Z-game-7.txt")
            self.assertIn("Helpful line", z.read("Player.log").decode())
            self.assertIn("previous", z.read("Player-prev.log").decode())
            self.assertLess(len(z.read("Player-prev.log")), 4096)
            data = b"".join(z.read(n) for n in z.namelist())
            for private in (b"PrivateName", b"7656119", b"[U:1:", b"abc@", b"127.0.0.1"):
                self.assertNotIn(private, data)
        self.assertFalse(self.posts)

    def bundled(self, *lines):
        """support-info.json and the earlier log's lines as a running game puts them into its bundle."""
        before = set(self.home.rglob("*-support-*.zip"))
        if lines:
            self.log().write_text("\n".join(lines) + "\n")
        self.play("bundle")
        bundle, = set(self.home.rglob("*-support-*.zip")) - before
        with zipfile.ZipFile(bundle) as z:
            return json.loads(z.read("support-info.json")), z.read("Player-prev.log").decode().splitlines() if lines else []

    PRIVATE = ("24.12.1987", "24.12.87", "10.1.2", "10.1.2.3", "10.1.2.3:443", "0.1.0.7", "0.1.0:443", "0.1.1", "0.1.0-dev", "::ffff:10.1.2.3")

    def test_bundle_names_the_versions(self):
        self.settings["player"] = {"version": "0.1.0"}
        self.managed()
        info, _ = self.bundled()
        self.assertEqual(info["gameVersion"], "0.1.0")
        self.assertNotIn("[redacted]", info["os"] + info["frameworkVersion"])
        self.assertRegex(info["os"], r" \d+\.")
        known = f"[info] game: 0.1.0 v0.1.0 (0.1.0) on {info['os']} ({info['os'].split()[-1]}) with {info['frameworkVersion']}."
        hidden = "[info] game: peers " + " ".join(self.PRIVATE) + " user 0.1.0 end"
        _, lines = self.bundled(known, hidden)
        self.assertEqual(lines, [known, "[info] game: peers " + "[redacted] " * len(self.PRIVATE) + "user [redacted] end"])
        # a bundle without the game knows the engine and the system alone
        self.log().write_text(known + "\n")
        out = self.home / "from-cli"
        out.mkdir()
        self.invoke("support", "--log", self.log(), "--out", out)
        bundle, = out.glob("*-support-*.zip")
        with zipfile.ZipFile(bundle) as z:
            self.assertEqual(z.read("Player.log").decode().splitlines(),
                             [known.replace("0.1.0 v0.1.0 (0.1.0)", "[redacted] [redacted] [redacted]")])

    def test_project_version_opens_no_address(self):
        """What a project writes as its version reaches support-info.json as it is; a log keeps it only in a version's form."""
        self.managed()
        self.bundled()
        for version in ("10.1.2.3", "studio@example.invalid", "1.2.3-10.1.2.3", "76561191234567890"):
            with self.subTest(version=version):
                self.settings["player"] = {"version": version}
                self.configure()
                info, lines = self.bundled(f"[info] game: peer {version} v{version} left")
                self.assertEqual(info["gameVersion"], version)
                self.assertEqual(lines, ["[info] game: peer [redacted] [redacted] left"])

    def test_boot_settings_and_bundle(self):
        self.managed()
        self.assertNotIn("unknown key", self.play("auto", render=True))
        self.assertIn("verified-boot", self.log().read_text())
        self.play("ui", render=True)
        self.assertIn("verified-ui", self.log().read_text())
        self.assertIn("verified-export", self.log().read_text())
        bundle, = self.home.rglob("*-support-*.zip")
        with zipfile.ZipFile(bundle) as z:
            self.assertEqual(json.loads(z.read("settings.json")), {"scale": 2})
            saves = json.loads(z.read("saves.json"))
            self.assertEqual((saves["count"], saves["slots"][0]["titleLength"]), (1, 11))
            self.assertNotIn(b"PrivateName", b"".join(z.read(n) for n in z.namelist()))
            self.assertNotIn(b"payload", z.read("saves.json"))
        self.assertFalse(self.posts)

    def test_category_consent_version_and_withdrawal(self):
        self.managed()
        self.play("unanswered")
        self.assertFalse(self.posts)
        self.play("usage")
        auth, schema, body = self.posts[-1]
        self.assertEqual((auth, schema, body["consent"]), ("Bearer public-ingest", "1", "usageData"))
        self.assertFalse(body["crashes"])
        by_name = {e["name"]: e["properties"] for e in body["events"] if "properties" in e}
        by_event = {e["name"]: e for e in body["events"]}
        self.assertIn("opened", by_name)
        self.assertIn("LevelOpened", by_event)
        self.assertIn("RichTelemetry", by_event)
        self.assertNotIn("CrashMarker", by_event)
        self.assertNotIn("properties", by_event["LevelOpened"])
        self.assertNotIn("properties", by_event["RichTelemetry"])
        self.assertEqual((by_event["LevelOpened"]["version"], by_event["LevelOpened"]["category"]), (2, "usage"))
        self.assertEqual(by_event["LevelOpened"]["data"], {"$v": 2, "level": 3, "tier": "Ranked", "duration": 12.5})
        rich_data = by_event["RichTelemetry"]["data"]
        self.assertEqual((rich_data["actor"], rich_data["target"], rich_data["asset"]), (str((1 << 32) | 42), str((2 << 32) | 99), "9876543210123"))
        self.assertEqual(rich_data["scores"]["length"], 2)
        self.assertEqual(rich_data["scores"]["items"][:2], [10, 25])
        self.assertIsInstance(rich_data["contact"], str)
        self.assertIn("[redacted]", rich_data["contact"])
        self.assertNotIn("alice@example.com", json.dumps(body))
        self.assertEqual(rich_data["outcome"], "CompletedWithMaximumBonusRank")
        self.assertEqual(rich_data["detail"], {"$v": 2, "rank": 5})
        self.assertEqual(by_name["accessibility"], [{"key": "subtitles", "value": "true"}])
        self.assertEqual({e["key"] for e in by_name["usage"]}, {"settings.music", "settings.subtitles", "hints"})
        self.assertNotIn("PrivateName", json.dumps(body))
        self.posts.clear()
        self.config["privacyVersion"] = 2
        self.configure()
        self.play("unanswered")
        self.assertFalse(self.posts)
        self.receiver.code = 503
        self.play("crashes")
        body = self.posts[-1][2]
        self.assertEqual((body["consentVersion"], body["consent"], body["events"]), (2, "crashReports", []))
        self.assertEqual(body["crashes"][0]["count"], 2)
        self.assertNotIn("PrivateName", json.dumps(body))
        self.assertNotIn("before-choice", json.dumps(body))
        self.posts.clear()
        self.receiver.code = 201
        self.play("typed_crash")
        crash_body = self.posts[-1][2]
        crash_events = {e["name"]: e for e in crash_body["events"]}
        self.assertEqual(crash_body["consent"], "crashReports")
        self.assertIn("CrashMarker", crash_events)
        self.assertNotIn("LevelOpened", crash_events)
        self.assertEqual((crash_events["CrashMarker"]["version"], crash_events["CrashMarker"]["category"]), (1, "crash"))
        self.assertEqual(crash_events["CrashMarker"]["data"], {"$v": 1, "code": 42})
        self.posts.clear()
        self.play("withdraw")
        self.play("resume")
        self.assertFalse(self.posts)

    def test_unexpected_and_explained_exit(self):
        self.config["flushIntervalSeconds"] = 3600  # the telemetry thread sleeps far past the limit unless the exit ends it
        self.managed()
        self.play("abort", code=17)
        self.interrupted(self.log())
        self.play("resume")
        self.assertIn("closed unexpectedly", self.log().read_text())
        self.assertEqual(self.posts[-1][2]["crashes"][0]["kind"], "unclean-exit")
        previous = json.dumps(self.posts[-1][2]["crashes"][0]["log"])
        self.assertIn("after-choice", previous)
        self.assertNotIn("before-choice", previous)
        self.assertNotIn("PrivateName", previous)
        self.noticed()
        self.play("", "-simulate-fatal=unexpected", code=70)
        self.play("resume")
        self.assertNotIn("closed unexpectedly", self.log().read_text())
        self.assertEqual(self.posts[-1][2]["crashes"][0]["kind"], "fatal-exit")

    def test_managed_request_and_release(self):
        player = Path(cli).parents[1] / "engine/player" / ("jage-player.exe" if os.name == "nt" else "jage-player")
        if sys.platform == "darwin" and player.is_file():
            exe = shutil.copy(player, self.home)
            (self.home / "player.json").write_text(json.dumps({"project": "sample", "development": False}))
            proc = subprocess.run([exe, "--headless", "--frames", "2", "-simulate-fatal=content"],
                                  env=self.env, cwd=self.home, text=True, capture_output=True, timeout=60)
            self.assertEqual(proc.returncode, 0, proc.stderr[-1200:])
        self.managed()
        self.assertIn("managed-detail", self.play("requested", code=40, render=True))
        self.assertIn("jage-fatal-dialog", self.log().read_text())

    def test_limits_retry_and_rejection(self):
        self.managed()
        self.receiver.code = 429
        self.play("burst")
        crashes = self.posts[-1][2]["crashes"]
        self.assertEqual(len(crashes), 5)
        self.receiver.code = 400
        self.play("resume")
        self.assertEqual(self.posts[-1][2]["crashes"], crashes)
        self.posts.clear()
        self.play("resume")
        self.assertFalse(self.posts)

    def test_requires_publisher_details(self):
        self.managed()
        for key in ("controller", "privacyContact"):
            value = self.config.pop(key)
            for missing in (None, "   "):
                with self.subTest(key=key, missing=missing):
                    if missing is not None:
                        self.config[key] = missing
                    self.configure()
                    self.play("disabled")
            self.config[key] = value
        self.assertFalse(self.posts)

    def test_previous_notice_does_not_fail_a_clean_run(self):
        self.play("")
        log = self.log()
        log.write_text("last message before interruption\n")
        self.interrupted(log)
        self.play("", "--fail-on", "warning")
        text = self.log().read_text()
        self.assertIn("closed unexpectedly", text)
        self.assertIn("last message before interruption", text)

    def test_session_state_survives_notice_dismissal(self):
        self.settings["player"] = {"product_name": self.home.name}
        self.managed()
        self.play("clean", "--fail-on", "error")
        log = self.log()
        marker = self.interrupted(log)
        self.play("interrupted", "--fail-on", "error")
        self.assertIn("verified-session-interrupted", log.read_text())
        self.assertFalse(marker.exists())
        self.noticed()
        self.play("clean", "--fail-on", "error")
        self.assertIn("verified-session-clean", log.read_text())

    def test_offline_expiry_and_boundary_on_restart(self):
        self.managed()
        self.receiver.code = 503
        self.play("crashes")
        consent_path, = self.home.rglob("jage-privacy/consent.json")
        state = json.loads(consent_path.read_text())
        self.assertTrue(state["items"])
        now = datetime.now(timezone.utc).replace(microsecond=0)
        stale_utc = (now - timedelta(days=7, seconds=120)).strftime("%Y-%m-%dT%H:%M:%SZ")
        for item in state["items"]:
            item["time"] = stale_utc
        consent_path.write_text(json.dumps(state))
        self.posts.clear()
        self.receiver.code = 201
        self.play("resume")
        self.assertFalse(self.posts)
        self.assertEqual(json.loads(consent_path.read_text())["items"], [])

        self.receiver.code = 503
        self.play("both")
        state = json.loads(consent_path.read_text())
        usage_tpl = next(i for i in state["items"] if "name" in i)
        crash_tpl = next(i for i in state["items"] if "kind" in i)
        now = datetime.now(timezone.utc).replace(microsecond=0)
        fmt = "%Y-%m-%dT%H:%M:%SZ"
        stale_u = dict(usage_tpl, id="a" * 32, time=(now - timedelta(days=7, seconds=120)).strftime(fmt))
        stale_c = dict(crash_tpl, id="b" * 32, time=(now - timedelta(days=7, seconds=120)).strftime(fmt))
        future_u = dict(usage_tpl, id="c" * 32, time=(now + timedelta(hours=1)).strftime(fmt))
        bad_c = dict(crash_tpl, id="d" * 32, time="not-a-utc-time")
        boundary_u = dict(usage_tpl, id="e" * 32, time=(now - timedelta(days=7) + timedelta(seconds=120)).strftime(fmt))
        recent_c = dict(crash_tpl, id="f" * 32, time=(now - timedelta(seconds=60)).strftime(fmt))
        state["items"] = [stale_u, stale_c, future_u, bad_c, boundary_u, recent_c]
        consent_path.write_text(json.dumps(state))
        self.posts.clear()
        self.receiver.code = 201
        self.play("resume")
        sent_events = {e["id"] for _, _, b in self.posts for e in b["events"]}
        sent_crashes = {c["id"] for _, _, b in self.posts for c in b["crashes"]}
        self.assertIn("e" * 32, sent_events)
        self.assertIn("f" * 32, sent_crashes)
        for dropped in ("a" * 32, "b" * 32, "c" * 32, "d" * 32):
            self.assertNotIn(dropped, sent_events)
            self.assertNotIn(dropped, sent_crashes)
        remaining = {i["id"] for i in json.loads(consent_path.read_text())["items"]}
        for dropped in ("a" * 32, "b" * 32, "c" * 32, "d" * 32):
            self.assertNotIn(dropped, remaining)

    def test_bad_endpoint_and_disabled_project(self):
        self.managed()
        self.config["endpoint"] = "http://example.invalid"
        self.configure()
        self.play("disabled")
        self.config["endpoint"] = f"http://127.0.0.1:{self.receiver.server_port}"
        self.config["selfHostedEu"] = False
        self.configure()
        self.play("disabled")
        self.assertFalse(self.posts)


    def consent_file(self):
        found = list(self.home.rglob("jage-privacy/consent.json"))
        self.assertEqual(len(found), 1, f"expected one consent.json under {self.home}, got {found}")
        return found[0]

    def test_offline_restart_lost_ack_and_batch_boundary_idempotent(self):
        self.config["flushIntervalSeconds"] = 3600
        self.managed()

        # Reserve an unused loopback port and keep it closed during the offline run so the endpoint URL and policy digest stay identical.
        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
        probe.close()

        self.config["endpoint"] = f"http://127.0.0.1:{port}/batch"
        self.configure()

        # Offline run: offline session accepts 25 batch.item events plus session_start and session_end (27 items, crossing the 20-item batch boundary).
        self.play("batch")
        cfile = self.consent_file()
        offline_state = json.loads(cfile.read_text(encoding="utf-8"))
        offline_items = offline_state["items"]
        offline_ids = [item["id"] for item in offline_items]
        self.assertEqual(len(offline_ids), len(set(offline_ids)))
        offline_batch_values = {
            prop["value"]
            for item in offline_items
            if item.get("name") == "batch.item"
            for prop in item.get("properties", [])
            if prop.get("key") == "value"
        }
        expected_values = {f"item-{i:02d}" for i in range(25)}
        self.assertEqual(offline_batch_values, expected_values)
        self.assertGreater(len(offline_items), 20)

        # Online receiver on the same port: bring the idempotent receiver online on the exact same port, dropping the reply on batch 1 after committing it.
        srv = ReusableHTTPServer(("127.0.0.1", port), Receiver)
        srv.code = 201
        srv.drop_reply_count = 2
        srv.committed = {}
        srv.duplicate_ids = 0
        srv.posts = []
        thread = threading.Thread(target=srv.serve_forever, args=(0.05,), daemon=True)
        thread.start()
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)

        # First online restart: first online restart commits batch 1 on the receiver, loses the acknowledgement, and exits retaining all IDs on disk.
        self.play("resume")
        # Second online restart: second online restart loses one more ack, then retries on the second flush with the exact same IDs and drains batch 2 across the 20-item boundary.
        self.play("resume_retry")
        batch_sizes = [len(body["events"]) + len(body["crashes"]) for _, _, body in srv.posts]
        self.assertGreaterEqual(len(batch_sizes), 4, batch_sizes)
        self.assertEqual(batch_sizes[0], 20, batch_sizes)
        self.assertEqual(batch_sizes[1], 20, batch_sizes)
        self.assertEqual(batch_sizes[2], 20, batch_sizes)
        self.assertGreater(batch_sizes[3], 0, batch_sizes)
        self.assertGreaterEqual(srv.duplicate_ids, 40)

        # Every original offline item ID must now be committed exactly once in the idempotent receiver.
        for oid in offline_ids:
            self.assertIn(oid, srv.committed)
        committed_batch_items = [item for item in srv.committed.values() if item.get("name") == "batch.item"]
        committed_values = {
            prop["value"]
            for item in committed_batch_items
            for prop in item.get("properties", [])
            if prop.get("key") == "value"
        }
        self.assertEqual(len(committed_batch_items), 25)
        self.assertEqual(committed_values, expected_values)

        # Restart after success: another restart after success must not re-send any of the originally acknowledged offline item IDs.
        posts_before = len(srv.posts)
        self.play("resume")
        phase3_ids = {
            item["id"]
            for _, _, body in srv.posts[posts_before:]
            for kind in ("events", "crashes")
            for item in body[kind]
        }
        self.assertEqual(phase3_ids.intersection(offline_ids), set())

    def test_expired_and_withdrawn_entries_stay_excluded(self):
        self.config["flushIntervalSeconds"] = 3600
        self.config["retentionDays"] = 7
        self.managed()

        # Queue live usage items offline (receiver returns 503) so consent.json persists them.
        self.receiver.code = 503
        self.play("usage")
        cfile = self.consent_file()
        state = json.loads(cfile.read_text(encoding="utf-8"))
        live_ids = {item["id"] for item in state["items"]}
        self.assertTrue(live_ids)

        expired_usage_id = "11111111111111111111111111111111"
        malformed_time_id = "22222222222222222222222222222222"
        unconsented_crash_id = "33333333333333333333333333333333"
        state["items"].append({
            "id": expired_usage_id, "sessionId": "00000000000000000000000000000001",
            "time": "2020-01-01T00:00:00Z", "name": "expired.event", "properties": [],
        })
        state["items"].append({
            "id": malformed_time_id, "sessionId": "00000000000000000000000000000001",
            "time": "not-a-timestamp", "name": "bad.time", "properties": [],
        })
        state["items"].append({
            "id": unconsented_crash_id, "sessionId": "00000000000000000000000000000001",
            "time": state["date"], "kind": "error", "type": "probe", "message": "excluded",
            "fingerprint": "abcdef0123456789", "count": 1, "log": [], "stackTrace": "",
        })
        cfile.write_text(json.dumps(state), encoding="utf-8")

        self.posts.clear()
        self.receiver.committed.clear()
        self.receiver.code = 201
        self.play("resume")
        sent_ids = {
            item["id"]
            for _, _, body in self.posts
            for kind in ("events", "crashes")
            for item in body[kind]
        }
        self.assertTrue(live_ids.issubset(sent_ids))
        self.assertNotIn(expired_usage_id, sent_ids)
        self.assertNotIn(malformed_time_id, sent_ids)
        self.assertNotIn(unconsented_crash_id, sent_ids)
        after_state = json.loads(cfile.read_text(encoding="utf-8"))
        remaining_ids = {item["id"] for item in after_state["items"]}
        self.assertFalse(remaining_ids.intersection({expired_usage_id, malformed_time_id, unconsented_crash_id}))

        # Queue fresh usage items while offline, withdraw consent, then restart online: withdrawn items stay excluded.
        self.posts.clear()
        self.receiver.code = 503
        self.play("usage")
        queued_before_withdraw = {item["id"] for item in json.loads(cfile.read_text(encoding="utf-8"))["items"]}
        self.assertTrue(queued_before_withdraw)
        self.posts.clear()
        self.receiver.code = 201
        self.play("withdraw")
        self.play("resume")
        self.assertFalse(self.posts)
        self.assertEqual(json.loads(cfile.read_text(encoding="utf-8"))["items"], [])


if __name__ == "__main__":
    unittest.main()
