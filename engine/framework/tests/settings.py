"""One real game process, with isolated preferences and a different product name."""
from contextlib import ExitStack
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv.pop(1)).resolve()


class Settings(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        home = stack.enter_context(temp_dir("jage-settings"))
        self.env = dict(os.environ, HOME=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"),
                        JAGE_USER_DATA_DIR=str(home / "data"), XDG_DATA_HOME=str(home), JAGE_BATCH="1")
        self.project = home / "Harbour"
        self.launch("new", "Harbour", "--folder", self.project, "--template", "game")
        config = self.project / "project.json"
        data = json.loads(config.read_text(encoding="utf-8"))
        data["settings"]["framework"] = True
        data["settings"]["player"]["product_name"] = home.name
        config.write_text(json.dumps(data), encoding="utf-8")
        self.file = self.project / "assets/settings/settings.json"
        self.file.parent.mkdir(exist_ok=True)
        self.rows = [
            dict(key="game.fov", type="range", default=70, min=60, max=110, step=5, unit="deg",
                 defaults={"phone": 65}, group="game", label="fov", hint="fov.hint"),
            dict(key="controls.raw", type="bool", group="controls", default=True, profiles=["desktop"]),
        ]
        self.declare()

    def declare(self):
        self.file.write_text(json.dumps(dict(format="jage-settings", version=1, settings=self.rows)), encoding="utf-8")

    def launch(self, *args, fail=False):
        p = subprocess.run([cli, *args], env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.assertEqual(p.returncode != 0, fail, f"{args} returned {p.returncode}\n{p.stdout}\n{p.stderr}")
        return p.stdout + p.stderr if fail else p.stdout

    def remote(self, attach, *args):
        self.launch("settings", *args, "--session", attach)

    def busy(self, editor, attach, *args):
        # a stopped editor stands for one in a long frame: the client says that it waits and then gets its answer
        os.kill(editor.pid, signal.SIGSTOP)
        client = subprocess.Popen([cli, "settings", *args, "--session", attach], env=self.env,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            said = client.stderr.readline()
        finally:
            os.kill(editor.pid, signal.SIGCONT)
        out, err = client.communicate(timeout=120)
        self.assertIn("waiting up to 60 s", said, out + err)
        self.assertEqual(client.returncode, 0, out + err)

    def settings(self, *args, fail=False):
        return self.launch("settings", *args, "--project", self.project, "--json", fail=fail)

    def test_profile(self):
        rows = {r["key"]: r for r in json.loads(self.settings("list", "--profile", "phone"))}
        self.assertFalse(rows["controls.raw"]["visible"])
        self.assertEqual(rows["game.fov"]["default"], 65)
        self.assertIn("hidden", self.settings("set", "controls.raw", "false", "--profile", "phone", fail=True))

    def test_validation(self):
        self.assertIn("step", self.settings("set", "game.fov", "71", fail=True))
        self.rows.append(self.rows[0])
        self.declare()
        self.assertIn("duplicate", self.settings("list", fail=True))

    def test_player_checks_declarations_before_setup(self):
        for path in (self.project / "source").glob("*.cs"):
            path.unlink()
        self.rows.append(self.rows[0])
        self.declare()
        output = self.launch("play", self.project, "--headless", "--frames", "1", "--fixed-hz", "60", fail=True)
        self.assertIn("duplicate setting game.fov", output)

    def test_disabled(self):
        config = self.project / "project.json"
        data = json.loads(config.read_text(encoding="utf-8"))
        del data["settings"]["framework"]
        config.write_text(json.dumps(data), encoding="utf-8")
        self.assertIn("framework disabled", self.settings("list", fail=True))

    def test_persistence(self):
        self.settings("set", "game.fov", "85")
        self.assertEqual(json.loads(self.settings("get", "game.fov"))["value"], 85)
        self.settings("reset", "game.fov")
        self.assertEqual(json.loads(self.settings("get", "game.fov"))["value"], 70)

    def test_session(self):
        for path in (self.project / "source").glob("*.cs"):
            path.unlink()
        self.settings("set", "game.fov", "85")
        attach = self.project.parent / "attach.json"
        self.env.update(JAGE_DEBUG_DIR=str(self.project.parent / "debug"), CI="1")
        editor = subprocess.Popen([cli, "editor", self.project, "--headless", "--attach", "--attach-file", attach],
                                  env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        try:
            limit = time.monotonic() + 60
            while not attach.exists() and editor.poll() is None and time.monotonic() < limit:
                time.sleep(0.05)
            self.assertTrue(attach.exists())
            with subprocess.Popen([cli, "mcp", "--attach", attach], env=self.env, text=True,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE) as client:
                def tool(name, args=None):
                    message = dict(jsonrpc="2.0", id=1, method="tools/call", params=dict(name=name, arguments=args or {}))
                    client.stdin.write(json.dumps(message) + "\n")
                    client.stdin.flush()
                    for line in client.stdout:
                        response = json.loads(line)
                        if response.get("id") == 1:
                            self.assertFalse(response["result"]["isError"], response)
                            return response["result"]["content"][0]["text"]
                    self.fail("editor disconnected")

                try:
                    tool("play.start")
                    limit = time.monotonic() + 90
                    while json.loads(tool("play.status"))["frames"] < 2:
                        self.assertLess(time.monotonic(), limit, "editor did not present the game")
                        time.sleep(0.05)
                    result = json.loads(tool("cli.settings", dict(args="get game.fov --session --json")))
                    self.assertEqual(json.loads(result["output"])["value"], 85)
                    self.remote(attach, "set", "game.fov", "100")
                    result = json.loads(tool("cli.settings", dict(args="get game.fov --session --json")))
                    self.assertEqual(json.loads(result["output"])["value"], 100)
                    args = "set display.mode fullscreen --session --json"
                    trial = json.loads(tool("cli.settings", dict(args=args)))
                    self.assertGreater(json.loads(trial["output"])["display_seconds"], 0)
                    self.remote(attach, "revert")
                    if os.name == "posix":
                        self.busy(editor, attach, "get", "game.fov")
                    result = json.loads(tool("cli.settings", dict(args="get display.mode --session --json")))
                    self.assertEqual(json.loads(result["output"])["value"], "windowed")
                    tool("cli.settings", dict(args=args))
                    self.remote(attach, "keep")
                    tool("play.stop")
                finally:
                    client.stdin.write('{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"window.quit"}}\n')
                    client.stdin.close()
                    editor.wait(timeout=30)
            self.assertEqual(json.loads(self.settings("get", "game.fov"))["value"], 100)
            self.assertEqual(json.loads(self.settings("get", "display.mode"))["value"], "fullscreen")
        finally:
            if editor.poll() is None:
                editor.terminate()
            _, err = editor.communicate(timeout=10)
            if editor.returncode != 0:
                self.fail(err)

    def test_game(self):
        self.rows.append(dict(key="game.shape", type="choice", default="Low",
                              choices=[dict(value="Low", term="low"), dict(value="Round", term="round")]))
        self.declare()
        for path in (self.project / "source").glob("*.cs"):
            path.unlink()
        (self.project / "source/Game.cs").write_bytes(Path(__file__).with_name("SettingsGame.cs").read_bytes())
        counter = Path(__file__).resolve().parents[3] / "csharp/Jage.Runtime/ThreadAllocations.cs"
        (self.project / "source" / counter.name).write_bytes(counter.read_bytes())
        self.launch("script", "build", self.project)
        self.settings("set", "game.fov", "85")
        self.launch("play", self.project, "--headless", "--frames", "2", "--fixed-hz", "60", "--fail-on", "error")
        self.assertEqual(json.loads(self.settings("get", "game.fov"))["value"], 95)


if __name__ == "__main__":
    unittest.main()
