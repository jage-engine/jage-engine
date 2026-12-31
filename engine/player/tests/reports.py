"""Exercise the shipped player, managed dialog, native queue, zone watchdog and CLI twins."""
import base64
import http.server
from contextlib import ExitStack
import json
import math
import re
import os
from pathlib import Path
import shutil
import subprocess
import sys
import threading
import time
import unittest

root = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(root / "tools/ci"))
from test_temp import temp_dir
from graphics_device import device_declared

jage = str(Path(sys.argv.pop(1)).resolve())


# The wire format of a player or zone report, independent of how a receiver stores it.
RECEIPT = re.compile("[0-9a-f]{32}")
COMMON = {"version", "id", "kind", "text", "build"}


def bounded(value, limit):
    return isinstance(value, str) and len(value.encode("utf-8")) <= limit


def valid(body, zone):
    if not isinstance(body, dict) or not COMMON <= body.keys():
        return False
    if type(body["version"]) is not int or body["version"] != 1 or not bounded(body["build"], 128):
        return False
    if not bounded(body["id"], 32) or not RECEIPT.fullmatch(body["id"]):
        return False
    if not bounded(body["text"], 8192) or not body["text"].strip():
        return False
    if zone:
        return (body.keys() == COMMON | {"zone"} and body["kind"] in ("error", "crash", "stall")
                and bounded(body["zone"], 128) and bool(body["zone"]))
    if body.keys() != COMMON | {"category", "scene", "position", "log", "machine", "jpeg"} or body["kind"] != "bug":
        return False
    if body["category"] not in ("Gameplay", "Graphics", "Audio", "Interface", "Other") or not bounded(body["scene"], 512):
        return False
    point, logs, machine = body["position"], body["log"], body["machine"]
    if not isinstance(point, list) or len(point) != 3 or not all(type(v) in (float, int) and math.isfinite(v) for v in point):
        return False
    if not isinstance(logs, list) or len(logs) > 200 or not all(bounded(line, 1024) for line in logs):
        return False
    if not isinstance(machine, dict) or machine.keys() != {"platform", "memoryMiB", "threads"}:
        return False
    if not bounded(machine["platform"], 64) or not all(type(machine[k]) is int and 0 <= machine[k] < 2**40 for k in ("memoryMiB", "threads")):
        return False
    if not isinstance(body["jpeg"], str):
        return False
    image = base64.b64decode(body["jpeg"], validate=True)
    return not image or (len(image) <= 2 << 20 and image.startswith(b"\xff\xd8") and image.endswith(b"\xff\xd9"))


class Sink(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        data = self.rfile.read(int(self.headers["Content-Length"]))
        self.server.posts.append((self.path, self.headers.get("Authorization"), json.loads(data)))
        self.send_response(self.server.code)
        if self.server.recover:
            self.server.code = 201
        self.send_header("Content-Length", "0")
        self.send_header("Retry-After", "2")
        self.end_headers()

    def log_message(self, *args):
        pass


class Reporting(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.home = Path(stack.enter_context(temp_dir("reports")))
        self.sink = stack.enter_context(http.server.HTTPServer(("127.0.0.1", 0), Sink))
        self.sink.code = 201
        self.sink.recover = False
        self.posts = self.sink.posts = []
        thread = threading.Thread(target=self.sink.serve_forever, args=(0.05,), daemon=True)
        thread.start()
        self.addCleanup(self.sink.shutdown)
        url = f"http://127.0.0.1:{self.sink.server_port}"
        self.env = dict(os.environ, HOME=str(self.home), JAGE_USER_CACHE_DIR=str(self.home / "cache"),
                        JAGE_USER_DATA_DIR=str(self.home / "data"), APPDATA=str(self.home), LOCALAPPDATA=str(self.home),
                        XDG_DATA_HOME=str(self.home), XDG_CACHE_HOME=str(self.home), CI="1", JAGE_BATCH="1",
                        JAGE_TEST_URL=url+"/reports", JAGE_ZONE_REPORT_URL=url+"/zone",
                        JAGE_ZONE_REPORT_TOKEN="zone-test", JAGE_REPORT_ZONE="east", JAGE_REPORT_EU="1")
        self.project = self.home / "game"
        (self.project / "source").mkdir(parents=True)
        (self.project / "scenes/main").mkdir(parents=True)
        (self.project / "project.json").write_text(json.dumps({
            "format": "jage-project", "version": 1, "name": "ReportGame",
            "documents": [{"name": "main", "kind": "scene", "path": "scenes/main", "boot": True, "persistent": False}],
            "settings": {"default_licence": "proprietary"},
            "profiles": [{"name": "desktop", "settings": {}}, {"name": "server", "settings": {}}]}))
        (self.project / "scenes/main/scene.json").write_text('{"format":"jage-scene","version":1,"name":"main","entities":[]}')
        (self.project / "source/ReportGame.csproj").write_text(
            '<Project Sdk="Microsoft.NET.Sdk"><Import Project="$(JageCSharpDir)Jage.Game.targets" /></Project>')
        shutil.copy(Path(__file__).with_name("ReportGame.cs"), self.project / "source")

    def command(self, *args, data=None, expected=0):
        proc = subprocess.run([jage, *args], env=self.env, cwd=self.home, text=True, input=data,
                              capture_output=True, timeout=160, errors="replace")
        output = proc.stdout + proc.stderr
        if "no native graphics device" in output and not device_declared():
            self.skipTest("no declared graphics device for the screenshot")
        self.assertEqual(proc.returncode, expected, output[-3500:])
        return proc.stdout

    def play(self, mode, server=False, expected=0):
        self.env["JAGE_TEST_MODE"] = mode
        flags = [] if server else (["--offscreen", "--size", "640x480", "--no-splash"] if mode == "dialog" else ["--headless"])
        self.command("serve" if server else "play", self.project, *flags, "--frames", "24", "--fixed-hz", "60", expected=expected)

    def test_ring_consent_retry_and_restart(self):
        self.command("script", "build", self.project)
        self.play("deny")
        self.play("cancel")
        self.play("unsafe")
        self.assertEqual(self.posts, [])
        self.sink.code = 503
        self.play("queue")
        self.assertEqual(len(self.posts), 1)
        path, auth, body = self.posts[0]
        self.assertEqual((path, auth, body["kind"]), ("/reports", None, "bug"))
        self.assertTrue(valid(body, False))
        self.assertEqual(len(body["log"]), 200)
        self.assertIn("entry-1 ", body["log"][0])
        self.assertIn("entry-200 ", body["log"][-1])
        for private in ("PrivateName", "ABCDEF", "before-consent"):
            self.assertNotIn(private, json.dumps(body))
        queued, = self.home.rglob("jage-reports/*.json")
        self.assertEqual(json.loads(queued.read_bytes()), body)
        self.play("unsafe")
        self.assertEqual(len(self.posts), 1)
        self.sink.code = 201
        self.play("resume")
        self.assertEqual([p[2] for p in self.posts], [body, body])
        self.play("resume")
        self.assertEqual(len(self.posts), 2)
        self.sink.code = 503
        self.play("queue")
        self.play("deny")
        self.play("resume")
        self.assertEqual(len(self.posts), 3)

    def test_retry_expiry_and_capacity(self):
        self.command("script", "build", self.project)
        self.sink.code = 429
        self.sink.recover = True
        self.play("retry")
        self.assertEqual(len(self.posts), 2)
        self.assertEqual(self.posts[0], self.posts[1])
        self.posts.clear()
        self.sink.code = 503
        self.sink.recover = False
        self.play("full")
        saved = list(self.home.rglob("jage-reports/*.json"))
        self.assertEqual(len(saved), 8)
        self.assertTrue(all(valid(json.loads(path.read_bytes()), False) for path in saved))
        old = time.time() - 8 * 86400
        for path in saved:
            os.utime(path, (old, old))
        self.play("resume")
        self.assertEqual(len(self.posts), 1)
        self.assertFalse(any(path.exists() for path in saved))

    def test_dialog(self):
        self.command("script", "build", self.project)
        self.play("dialog")
        self.assertEqual(len(self.posts), 1)
        body = self.posts[0][2]
        self.assertTrue(valid(body, False))
        self.assertTrue(body["machine"]["platform"])
        self.assertEqual((body["scene"], body["position"], body["category"]), ("harbour", [1, 2, 3], "Graphics"))
        self.assertNotIn("PrivateName", json.dumps(body))
        self.assertIn("Stuck", body["text"])
        self.assertTrue(base64.b64decode(body["jpeg"], validate=True).startswith(b"\xff\xd8"))

    def test_zone(self):
        self.command("script", "build", self.project, "--server")
        self.play("die", True, 17)
        self.env["JAGE_ZONE_STALL_SECONDS"] = "1"
        self.play("stall", True)
        self.assertEqual([p[2]["kind"] for p in self.posts], ["crash", "error", "stall"])
        self.assertEqual(self.posts[0][2]["build"], self.posts[1][2]["build"])
        self.posts.clear()
        self.env.pop("JAGE_ZONE_STALL_SECONDS")
        self.play("errors", True)
        self.assertEqual(len(self.posts), 30)
        self.assertEqual(sum("duplicate" in p[2]["text"] for p in self.posts), 1)
        for path, auth, body in self.posts:
            self.assertTrue(valid(body, True))
            self.assertEqual((path, auth, body["zone"], body["kind"]), ("/zone", "Bearer zone-test", "east", "error"))
            self.assertNotIn("PrivateName", json.dumps(body))

    def test_scrubber(self):
        dirty = ('Door stuck player Alex /Users/Alice/file, C:\\Users\\Bob\\file, \\server\\user, '
                 'https://key@example.org/?token=hunter 10.1.2.3:443 [2001:db8::1] 01:23:45:67:89:ab '
                 'alice@example.org username = Jane "private chat" Bearer TopSecret token=short Authorization:Bearer SecretPass '
                 '“ChatName” «Private line» JAGE_ZONE_REPORT_TOKEN: hidden JAGE_USERNAME: Grey '
                 'C:\\Users\\First Lastname\\Documents\\My PrivateFile.txt, '
                 '{"password":"abc","account":"nobody"} abcdef1234567890abcdef1234567890')
        clean = json.loads(self.command("report", "scrub", "--text", dirty))["text"]
        self.assertIn("stuck", clean)
        for token in ("Alex", "SecretPass", "Alice", "Bob", "server", "example", "hunter", "10.1", "db8", "01:23", "Jane",
                      "ChatName", "Private", "Grey", "hidden", "Lastname", "TopSecret", "short", "abc", "nobody"):
            self.assertNotIn(token, clean)

    def test_scrubber_hides_numbers_with_dots(self):
        """A report's text is the player's: no version is known here, and a date or a short address looks like one."""
        def clean(text):
            return json.loads(self.command("report", "scrub", "--text", text))["text"]

        for private in ("24.12.1987", "24.12.87", "1.2.1987", "10.1.2", "v10.1.2", "(10.1.2)", "10.1.2-dev", "10.0.26100",
                        "10.1.2.3", "10.1.2.3:443", "[10.1.2.3]", "10.1.2:80", "::1", "[2001:db8::1]", "555.123.4567"):
            self.assertEqual(clean(f"peer {private} left"), "peer [redacted] left", private)
        self.assertEqual(clean("build 0.1 on 27.2 ran"), "build 0.1 on 27.2 ran")

    def test_cli_mcp(self):
        args = ["check", "--endpoint", "http://127.0.0.1:8000/reports"]
        self.assertTrue(json.loads(self.command("report", *args))["valid"])
        self.command("report", "check", "--endpoint", "http://example.org", expected=1)
        requests = [("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                    "clientInfo": {"name": "reports", "version": "1"}}),
                    ("tools/call", {"name": "cli.report", "arguments": {"args": " ".join(args)}})]
        lines = "".join(json.dumps(dict(jsonrpc="2.0", id=i, method=m, params=p))+"\n" for i, (m, p) in enumerate(requests, 1))
        reply = json.loads(self.command("mcp", "--allow", self.home, data=lines).splitlines()[-1])
        self.assertFalse(reply["result"]["isError"])
        self.assertEqual(json.loads(reply["result"]["content"][0]["text"])["exit_code"], 0)
        self.assertEqual(self.posts, [])


if __name__ == "__main__":
    unittest.main(verbosity=2)
