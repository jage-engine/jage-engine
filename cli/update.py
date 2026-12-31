"""cli.update: both names of the engine update against a folder feed and the installed launcher."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

jage, launcher, standin = (Path(arg).resolve() for arg in sys.argv[1:])
old, new = "a1a1a1a1a1a1", "b2b2b2b2b2b2"


class Update(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.feed = work / "folder feed"
        cls.environment = dict(os.environ, JAGE_BATCH="1", JAGE_EXPORT_HOME=str(work / "publisher"), JAGE_USER_CACHE_DIR=str(work / "cache"),
                               JAGE_USER_DATA_DIR=str(work / "data"), JAGE_EXPORT_SIGNING_KEY="")

        def publish(*args):
            return subprocess.check_output([jage, *args], env=cls.environment, cwd=work, stdin=subprocess.DEVNULL)

        system = json.loads(publish("contract", "--json"))["engine"]["system"]
        root = work / "install"
        (root / "bin").mkdir(parents=True)
        shutil.copy2(standin, root / "bin" / jage.name)
        shutil.copy2(launcher, root / "bin" / launcher.name)
        share = root / "share/jage"
        share.mkdir(parents=True)
        for commit, version in ((old, "1.0.0"), (new, "1.1.0")):
            identity = dict(format="jage-engine", version=version, commit=commit, platform=system.split("-")[0], system=system, profile="editor")
            (share / "engine.json").write_text(json.dumps(identity), encoding="utf-8")
            (share / "standin.cfg").write_bytes(f"commit={commit}\n".encode())
            publish("engine", "pack", "--root", root, "--feed", cls.feed)

    def setUp(self):
        self.home = work / self._testMethodName
        self.env = dict(self.environment, JAGE_EXPORT_HOME=str(self.home))
        self.current = self.home / "current/bin" / jage.name

    def command(self, *args, program=jage, code=0):
        result = subprocess.run([program, *args], env=self.env, cwd=work, stdin=subprocess.DEVNULL, capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(result.returncode, code, f"{args}: {result.stderr[:400]} {result.stdout[:200]}")
        return result.stdout.strip()

    def install(self, current):
        self.command("engine", "install", "--from", self.feed, "--commit", current, "--use")
        self.assertIn(current, self.command("version", program=self.current))

    def test_switch_and_go_back(self):
        self.install(old)
        last = self.command("update", "--from", self.feed).splitlines()[-1]
        self.assertIn("command line, editor and player", last)
        self.assertIn(f"from 1.0.0+{old} to 1.1.0+{new}", last)
        self.assertIn(f"jage engine use {old}", last)
        self.assertIn(new, self.command("version", program=self.current))
        self.command("engine", "use", old)
        self.assertIn(old, self.command("version", program=self.current))
        print(last)

    def test_removed_engine_needs_reinstall(self):
        self.install(old)
        last = self.command("engine", "update", "--from", self.feed, "--keep", "1").splitlines()[-1]
        self.assertFalse((self.home / old / "engine").exists())
        self.assertIn(f"jage engine install --from <feed> --commit {old} --use", last)

    def test_newest_stays_selected(self):
        self.install(new)
        self.command("export", "feeds", "add", "local", self.feed)

        def state():
            return [(s.st_ino, s.st_mtime_ns) for s in ((self.home / "current/selected").stat(), self.current.stat())]

        before = state()
        last = self.command("update").splitlines()[-1]
        self.assertIn("Nothing changed", last)
        self.assertIn(new, last)
        self.assertEqual(state(), before)
        self.assertFalse((self.home / old).exists())
        self.assertIn(new, self.command("version", program=self.current))
        result = json.loads(self.command("update", "--json"))
        self.assertFalse(result["updated"])
        self.assertEqual(result, json.loads(self.command("engine", "update", "--json")))
        self.assertEqual(result, json.loads(self.command("update", "--progress").splitlines()[-1])["result"])
        print(last)

    def test_missing_feed(self):
        self.install(old)
        message = self.command("update", code=1)
        self.assertIn("jage export feeds add", message)
        self.assertIn("jage update --from", message)
        self.assertEqual(message, self.command("engine", "update", code=1))

    def test_help_and_usage_error(self):
        self.assertTrue(any(line.startswith("  update ") for line in self.command("help").splitlines()), "jage help lacks update")
        help_text = self.command("help", "update")
        self.assertEqual(help_text, self.command("engine", "update", "--help"))
        self.assertEqual(help_text, self.command("update", "-h"))
        self.assertEqual(self.command("update", "--keep", "0", code=2), self.command("engine", "update", "--keep", "0", code=2))

    def test_mcp_help_without_project_code(self):
        requests = [json.dumps({"jsonrpc": "2.0", "id": i, "method": "tools/call", "params": {"name": name, "arguments": {"args": args}}})
                    for i, (name, args) in enumerate((("cli.engine", "update --help"), ("cli.update", "--help")))]
        output = subprocess.check_output([jage, "mcp", "--no-code"], input="\n".join(requests) + "\n", text=True, cwd=work, env=self.env)
        replies = [json.loads(line)["result"] for line in output.splitlines()]
        self.assertEqual(len(replies), 2)
        for reply in replies:
            self.assertFalse(reply["isError"], reply)
        full, short = [json.loads(reply["content"][0]["text"])["help"] for reply in replies]
        self.assertEqual(full, short)


with temp_dir("cli-update") as work:
    unittest.main(argv=[sys.argv[0]], verbosity=2)
