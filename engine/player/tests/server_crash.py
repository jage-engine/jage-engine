"""player.server_crash: a built dedicated server records its own native fault and its next start reports it once (manual 26, "Native crash records").

Usage: server_crash.py <jage> <platform>. A development server build faults at a frame through JAGE_PLAYER_NATIVE_FAULT; the restart hands the
record to Application.PreviousCrash and to the zone receiver as one crash event of the crashed build, kept on disk while the receiver refuses
it; a caught managed null reference, an orderly run, a release build and a client build run with --server leave and read none."""
import http.server
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import threading
import unittest

root = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(root / "tools/ci"))
from graphics_device import device_declared, no_device  # noqa: E402
from test_temp import temp_dir  # noqa: E402

jage = Path(sys.argv.pop(1)).resolve()
platform = sys.argv.pop(1)
token = "zone-secret-" + os.urandom(8).hex()
game = """
using System;
using System.IO;
using System.Runtime.CompilerServices;
using Jage;
[assembly: Game(typeof(CrashGame))]
public sealed class Box { public int Value; }
public sealed class CrashGame : IGame
{
    [MethodImpl(MethodImplOptions.NoInlining)]
    static void Poke(Box? box) { box!.Value = 1; }

    public void Setup(GameSetup game)
    {
        string? path = Environment.GetEnvironmentVariable("JAGE_TEST_RECEIPTS");
        if (path == null) return;
        if (Environment.GetEnvironmentVariable("JAGE_TEST_NULL") == "1")
        {
            try { Poke(null); }
            catch (NullReferenceException) { File.AppendAllText(path, "caught\\n"); }
        }
        File.AppendAllText(path, Application.BuildId + " " + Application.PreviousCrash + "\\n");
    }
}
"""


class Receiver(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.server.refuse:
            self.server.refused.append(body)
            self.send_response(503)
        else:
            self.server.events.append(body)
            self.send_response(201)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *args):
        pass


def symbolise(exe, offset):
    if platform == "macos":
        load = 0x100000000
        command = ["atos", "-o", str(exe), "-l", hex(load), hex(load + offset)]
    else:
        command = ["addr2line", "-f", "-C", "-e", str(exe), hex(offset)]
    return subprocess.run(command, capture_output=True, text=True, timeout=60).stdout


class ServerCrash(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.folder = temp_dir("server-crash")
        cls.home = Path(cls.folder.__enter__())
        cls.addClassCleanup(cls.folder.__exit__, None, None, None)
        cls.env = dict(os.environ, HOME=str(cls.home), XDG_DATA_HOME=str(cls.home), XDG_CACHE_HOME=str(cls.home / "cache"),
                       JAGE_USER_CACHE_DIR=str(cls.home / "cache"), JAGE_USER_DATA_DIR=str(cls.home / "data"), JAGE_BATCH="1", CI="1")
        for name in ("JAGE_PLAYER_NATIVE_FAULT", "JAGE_ZONE_REPORT_URL"):
            cls.env.pop(name, None)
        cls.project = cls.home / "game"
        (cls.project / "scenes/main").mkdir(parents=True)
        (cls.project / "scenes/main/scene.json").write_text('{"format":"jage-scene","version":1,"name":"main","entities":[]}')
        (cls.project / "project.json").write_text(json.dumps({
            "format": "jage-project", "version": 1, "name": "CrashGame",
            "documents": [{"name": "main", "kind": "scene", "path": "scenes/main", "boot": True, "persistent": False}],
            "settings": {"default_licence": "proprietary"},
            "profiles": [{"name": "desktop", "settings": {}}, {"name": "server", "settings": {}}]}))
        (cls.project / "source").mkdir()
        (cls.project / "source/CrashGame.csproj").write_text(
            '<Project Sdk="Microsoft.NET.Sdk"><Import Project="$(JageCSharpDir)Jage.Game.targets" /></Project>')
        (cls.project / "source/CrashGame.cs").write_text(game)
        cls.build("server", "--server", "--development")
        cls.build_id = json.loads((cls.home / "server/manifest.json").read_text())["identity"]["build"]

    @classmethod
    def build(cls, name, *options):
        result = subprocess.run([jage, "build", cls.project, "--platform", platform, "--out", cls.home / name, "--lock-wait", "600", *options],
                                env=cls.env, cwd=cls.home, capture_output=True, timeout=1200, text=True, errors="replace")
        output = result.stdout + result.stderr
        if result.returncode and no_device(output):
            return output
        assert result.returncode == 0, f"jage build {name} exited {result.returncode}: {output[-3000:]}"
        return ""

    def setUp(self):
        self.data = self.home / self._testMethodName
        self.data.mkdir()
        self.receipts = self.data / "receipts"
        self.run_env = dict(self.env, HOME=str(self.data), XDG_DATA_HOME=str(self.data), JAGE_USER_DATA_DIR=str(self.data / "data"), JAGE_TEST_RECEIPTS=str(self.receipts))
        self.sink = http.server.HTTPServer(("127.0.0.1", 0), Receiver)
        self.sink.events, self.sink.refused, self.sink.refuse = [], [], False
        listener = threading.Thread(target=self.sink.serve_forever, args=(0.05,), daemon=True)
        listener.start()
        self.addCleanup(listener.join)
        self.addCleanup(self.sink.server_close)
        self.addCleanup(self.sink.shutdown)
        self.run_env.update(JAGE_ZONE_REPORT_URL=f"http://127.0.0.1:{self.sink.server_port}/zone", JAGE_ZONE_REPORT_TOKEN=token,
                            JAGE_REPORT_ZONE="crash-zone", JAGE_REPORT_EU="1")

    def executable(self, name):
        app = next((self.home / name).glob("*.app"), None)
        return app / "Contents/MacOS" / app.stem if app else self.home / name / "jage-player"

    def play(self, name="server", fault=0, flags=(), frames=120):
        env = dict(self.run_env)
        if fault:
            env["JAGE_PLAYER_NATIVE_FAULT"] = str(fault)
        result = subprocess.run([self.executable(name), "--batch-mode", "--frames", str(frames), "--fixed-hz", "60", *flags],
                                env=env, cwd=self.data, timeout=300, capture_output=True, text=True, errors="replace")
        self.last = result
        lines = self.receipts.read_text().splitlines() if self.receipts.exists() else []
        self.assertTrue(lines, f"the game's setup did not run: exit {result.returncode}\n{(result.stdout + result.stderr)[-3000:]}")
        return result.returncode, lines[-1].partition(" ")[2]

    def log_folder(self):
        """The folder of the one player.log below JAGE_USER_DATA_DIR; no bundle logs into Library/Logs while that is set."""
        logs = [p.parent for p in self.data.rglob("player.log") if "Logs" not in p.relative_to(self.data).parts]
        self.assertEqual(len(logs), 1, logs)
        return logs[0]

    def test_a_native_fault_reaches_the_restart_once_with_its_build(self):
        code, previous = self.play(fault=2)
        self.assertIn(-code, (signal.SIGSEGV, signal.SIGBUS), f"no native fault: exit {code}\n{self.last.stderr[-2000:]}")
        self.assertEqual(previous, "")
        record = self.log_folder() / "jage-server-crash"
        self.assertTrue(record.is_file(), "the fault left no record beside the log")
        self.assertEqual(record.stat().st_mode & 0o777, 0o600)
        raw = record.read_bytes()
        for secret in (token, str(self.data), str(self.home), str(Path.home())):
            self.assertNotIn(secret.encode(), raw)

        self.sink.refuse = True
        code, previous = self.play()
        self.sink.refuse = False
        self.assertEqual(code, 0, self.last.stderr[-2000:])
        self.assertFalse(record.exists() or record.with_name("jage-server-crash.tmp").exists())
        self.assertEqual(self.sink.events, [])
        event = json.loads(previous)
        self.assertEqual(set(event), {"version", "build", "engine", "platform", "time", "signal", "number", "code", "address", "thread",
                                      "modules", "frames"})
        self.assertEqual((event["version"], event["build"], event["address"]), (1, self.build_id, "0x10"))
        self.assertIn(event["signal"], ("SIGSEGV", "SIGBUS"))
        self.assertGreater(event["thread"]["id"], 0)
        self.assertTrue(2 <= len(event["frames"]) <= 64 and 1 <= len(event["modules"]) <= 24)
        top = event["frames"][0]
        self.assertEqual(event["modules"][top["module"]]["name"], "jage-player")
        self.assertRegex(event["modules"][top["module"]]["id"], r"^[0-9a-f]{32,64}$")
        self.assertIn("deliberate_native_fault", symbolise(self.executable("server"), int(top["offset"], 16)))

        for frames in (120, 30):
            self.assertEqual(self.play(frames=frames), (0, ""))
        crashes = [e for e in self.sink.events if e["kind"] == "crash"]
        self.assertEqual(len(crashes), 1, self.sink.events)
        self.assertEqual((crashes[0]["build"], crashes[0]["zone"]), (self.build_id, "crash-zone"))
        self.assertEqual(json.loads(crashes[0]["text"]), event)
        self.assertTrue(all(e["id"] == crashes[0]["id"] for e in self.sink.refused if e["kind"] == "crash"))
        self.assertEqual([p.name for p in self.data.rglob("jage-zone-*/*.json")], [])
        self.assertNotIn(token, json.dumps(self.sink.events + self.sink.refused))

    def test_a_fault_of_a_run_with_its_own_log_still_reaches_the_restart(self):
        self.assertEqual(self.play(frames=30), (0, ""))
        record = self.log_folder() / "jage-server-crash"
        code, previous = self.play(fault=2, flags=("--log", str(self.data / "batch.log")))
        self.assertIn(-code, (signal.SIGSEGV, signal.SIGBUS), f"no native fault: exit {code}\n{self.last.stderr[-2000:]}")
        self.assertTrue((self.data / "batch.log").is_file() and record.is_file(), "the record is not in the server's folder")
        code, previous = self.play(frames=30)
        self.assertEqual((code, json.loads(previous)["build"]), (0, self.build_id))

    def test_a_managed_null_reference_stays_with_the_runtime(self):
        self.run_env["JAGE_TEST_NULL"] = "1"
        self.assertEqual(self.play(frames=30), (0, ""))
        self.assertIn("caught", self.receipts.read_text().splitlines())
        self.assertFalse((self.log_folder() / "jage-server-crash").exists())
        del self.run_env["JAGE_TEST_NULL"]
        self.assertEqual(self.play(frames=30), (0, ""))
        self.assertEqual([e for e in self.sink.events if e["kind"] == "crash"], [])

    def test_an_orderly_run_and_a_damaged_record_report_nothing(self):
        for _ in range(2):
            self.assertEqual(self.play(frames=30), (0, ""))
        record = self.log_folder() / "jage-server-crash"
        self.assertFalse(record.exists())
        record.write_bytes(b"short")
        self.assertEqual(self.play(frames=30), (0, ""))
        self.assertFalse(record.exists())
        kept = self.data / "kept"
        kept.write_text("unchanged")
        record.symlink_to(kept)
        self.assertEqual(self.play(frames=30), (0, ""))
        self.assertFalse(record.is_symlink())
        self.assertEqual(kept.read_text(), "unchanged")
        self.assertEqual([e for e in self.sink.events if e["kind"] == "crash"], [])

    def test_a_release_server_ignores_the_fault_switch(self):
        self.build("release", "--server")
        self.assertEqual(self.play("release", fault=2, frames=30), (0, ""))
        self.assertFalse((self.log_folder() / "jage-server-crash").exists())

    def test_a_client_build_run_as_a_server_records_and_reads_nothing(self):
        output = self.build("client", "--development", "--coreclr")
        if output:
            self.assertFalse(device_declared(), f"a graphics device is declared on this machine and none was made: {output[-2000:]}")
            self.skipTest("no graphics device: the client build run as a server is not checked")
        code, _ = self.play(fault=2)
        self.assertIn(-code, (signal.SIGSEGV, signal.SIGBUS))
        server_record = self.log_folder() / "jage-server-crash"
        initial = server_record.read_bytes()
        code, previous = self.play("client", fault=2, flags=("--server",))
        self.assertIn(-code, (signal.SIGSEGV, signal.SIGBUS), "the client's development build did not fault")
        self.assertEqual(previous, "")
        records = sorted(p for p in self.data.rglob("jage-server-crash*") if p.name != "jage-server-crash.lock")
        self.assertEqual(records, [server_record])
        self.assertEqual(server_record.read_bytes(), initial)
        for folder in {p.parent for p in self.data.rglob("player.log")} - {server_record.parent}:
            shutil.copy(server_record, folder / "jage-server-crash")
            self.assertEqual(self.play("client", flags=("--server",), frames=30), (0, ""))
            self.assertEqual((folder / "jage-server-crash").read_bytes(), initial)
        code, previous = self.play()
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(previous)["build"], self.build_id)
        records = [e for e in self.sink.events if e["kind"] == "crash" and e["text"].startswith("{")]
        self.assertEqual([json.loads(e["text"]) for e in records], [json.loads(previous)])


if __name__ == "__main__":
    unittest.main(verbosity=2)
