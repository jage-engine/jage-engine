"""Public sequence file contract, including the project-wide file transaction."""
from contextlib import ExitStack
import json
from pathlib import Path
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

JAGE = sys.argv.pop(1)


def sequence(**fields):
    return dict(format="jage-sequence", version=1, duration_ns=100, frame_rate=30,
                bindings=[dict(name="ship", kind="scene")], tracks=[], **fields)


def track(**fields):
    return {**dict(id=1, type="property", path="Light.intensity", target="ship",
                   keys=[dict(t=80, v=2.39), dict(t=0, v=0, ease="OutCubic")]), **fields}


class Document(unittest.TestCase):
    def setUp(self):
        scratch = ExitStack()
        self.addCleanup(scratch.close)
        self.root = scratch.enter_context(temp_dir("sequence-document"))
        self.assets = self.root / "assets"
        self.assets.mkdir()
        (self.root / "project.json").write_text("{}", encoding="utf-8")
        self.file = self.assets / "shot.sequence.json"

    def put(self, value, path=None):
        (path or self.file).write_text(json.dumps(value), encoding="utf-8")

    def cli(self, *args, code=0):
        result = subprocess.run([JAGE, "sequence", *args], capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(result.returncode, code, result.stdout + result.stderr)
        return result.stdout + result.stderr

    def info(self):
        return json.loads(self.cli("info", self.file, "--json"))

    def test_round_trip(self):
        doc = sequence(markers=[dict(t=3, name="cut")])
        doc["tracks"] = [dict(id=5, type="action", clips=[
            dict(start_ns=40, action="signal", args=dict(name="out")),
            dict(start_ns=10, action="signal", args=dict(name="in"))]), track()]
        self.put(doc)
        self.cli("migrate", self.file)
        canonical = self.file.read_bytes()
        parsed = json.loads(canonical)
        self.assertEqual(list(parsed)[:2], ["format", "version"])
        first, second = parsed["tracks"]
        self.assertEqual(first["keys"][0]["t"], 0)
        self.assertEqual(first["keys"][1]["v"], 2.39)
        self.assertEqual(second["clips"][0]["start_ns"], 10)
        self.cli("migrate", self.file)
        self.assertEqual(canonical, self.file.read_bytes())
        self.put(dict(reversed(list(doc.items()))))
        self.cli("migrate", self.file)
        self.assertEqual(canonical, self.file.read_bytes())

    def test_recover(self):
        for bad in [track(type="unknown"), track(keys=[dict(t=-1, v=2)]),
                    track(keys=[dict(t=0, v=1), dict(t=0, v=2)]),
                    track(keys=[dict(t=2, v=4, ease="no")]), track(target="absent"),
                    track(keys=[dict(t=2**63, v=1)]), track(path="")]:
            with self.subTest(bad=bad):
                doc = sequence()
                doc["tracks"] = [bad, track(id=2)]
                self.put(doc)
                report = self.info()
                self.assertEqual(report["tracks"], 1)
                issue, = report["issues"]
                self.assertIn(self.file.name, issue)
                self.assertIn("track 1", issue)
                self.cli("validate", self.file, code=3)

    def test_future_and_malformed(self):
        for text in ["", "[]", '{"format":"jage-sequence","version":1,"tracks":[]}',
                     json.dumps({**sequence(), "version": 2})]:
            with self.subTest(text=text):
                self.file.write_text(text, encoding="utf-8")
                reason = self.cli("validate", self.file, code=3)
                self.assertIn(self.file.name, reason)
                if '"version": 2' in text:
                    self.assertIn("version 2", reason)

    def test_migration_transaction(self):
        self.put(sequence())
        before = self.file.read_bytes()
        self.cli("migrate", self.root, "--dry-run")
        self.assertEqual(before, self.file.read_bytes())
        other = self.assets / "sub" / "bad.sequence.json"
        other.parent.mkdir()
        self.put({**sequence(), "version": 9}, other)
        self.cli("migrate", self.root, code=3)
        self.assertEqual(before, self.file.read_bytes())
        self.put(sequence(), other)
        self.cli("migrate", self.root)
        self.assertNotEqual(before, self.file.read_bytes())
        self.assertEqual(other.read_bytes(), self.file.read_bytes())
        self.assertTrue((self.root / "cache/recovery/kept").is_dir())

    def test_missing_asset(self):
        doc = sequence()
        doc["tracks"] = [dict(id=3, type="animation", target="ship",
                              clips=[dict(start_ns=5, clip="1000000000000000")])]
        self.put(doc)
        error = self.cli("validate", self.root, code=3)
        self.assertIn("track 3", error)
        self.assertIn("clip 0", error)
        self.assertIn("1000000000000000", error)
        doc["tracks"][0]["clips"][0]["clip"] = "file.clip.json"
        self.put(doc)
        self.cli("validate", self.file, code=3)

    def test_nesting(self):
        entries = []
        for i in range(1, 10):
            name = f"{i}.sequence.json"
            entries.append(dict(path=name, id=f"{i:016x}", licence="test"))
            self.put(sequence(), self.assets / name)
        self.put(dict(entries=entries), self.root / "assets.manifest.json")

        def nest(parent, child):
            doc = sequence()
            doc["tracks"] = [dict(id=2, type="sequence", clips=[
                dict(start_ns=0, sequence=f"{child:016x}", bindings={"ship": "ship"})])]
            self.put(doc, self.assets / f"{parent}.sequence.json")

        for i in range(1, 8):
            nest(i, i + 1)
        self.cli("validate", self.root)
        nest(8, 9)
        self.assertIn("9.sequence.json", self.cli("validate", self.root, code=3))
        nest(2, 1)
        self.assertIn("cycle", self.cli("validate", self.root, code=3))

    def test_mcp(self):
        self.put(sequence())
        args = f'info "{self.file}" --json'
        params = dict(name="cli.sequence", arguments=dict(args=args))
        request = dict(jsonrpc="2.0", id=1, method="tools/call", params=params)
        result = subprocess.run([JAGE, "mcp", "--allow", str(self.root)], input=json.dumps(request) + "\n", timeout=30,
                                text=True, capture_output=True, encoding="utf-8", cwd=self.root)
        response = json.loads(result.stdout)
        self.assertFalse(response["result"]["isError"])
        body = json.loads(response["result"]["content"][0]["text"])
        self.assertEqual(body["exit_code"], 0)
        self.assertEqual(json.loads(body["output"]), self.info())

    def test_usage(self):
        self.cli("migrate", code=2)
        self.cli("info", self.root, "--dry-run", code=2)
        self.cli("validate", self.root, "--unknown", code=2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
