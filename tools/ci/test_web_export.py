"""Exercise the web export check with a build log and a native report, without a compiler or browser."""
import contextlib
import io
import json
from pathlib import Path
import subprocess
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_web_export as export  # noqa: E402


class WebExport(unittest.TestCase):
    def build(self, platform, log):
        def command(args, **kwargs):
            if args[1] == "verify":
                raise StopIteration
            if "--module" in args:
                return subprocess.CompletedProcess(args, 1, "JAGE_WEB_GAME")
            if args[1] == "build" and "--census-module" not in args:
                return subprocess.CompletedProcess(args, 1, "--census-module")
            if args[1] == "build":
                self.assertEqual("--development" in args, platform == "linux")
                self.assertEqual(kwargs["stderr"], subprocess.STDOUT)
                return subprocess.CompletedProcess(args, 0, log)
            return subprocess.CompletedProcess(args, 0, "")

        with patch.object(export.sys, "platform", platform), patch.object(export, "copy_project"), \
                patch.object(export.subprocess, "run", command), contextlib.redirect_stdout(io.StringIO()):
            export.run(Path("host"), Path("web"), Path("work"))

    def native(self, value, steps=600):
        report = {"frames": 600, "steps": steps, "entities": 216, "world_hash": value}
        with patch.object(export.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, json.dumps(report))) as play:
            result = export.native_hash("jage", "project", "module", {})
            play.assert_called_once_with(["jage", "play", "project", "--module", "module", "--headless", "--json",
                                          "--frames", "600", "--fixed-hz", "60"],
                                         env={}, text=True, stdout=subprocess.PIPE, check=True)
            return result

    def test_native_hash_keeps_every_bit_and_follows_the_run(self):
        for value in (1, 2**63 + 1, 2**64 - 1):
            self.assertEqual(self.native(f"0x{value:016x}"), str(value))

    def test_incomplete_native_run_gives_no_reference(self):
        with self.assertRaises(RuntimeError):
            self.native("0x0000000000000001", steps=599)
        with self.assertRaises(RuntimeError):
            self.native("0xdead")

    def test_requested_shader_failure_stops_a_successful_build(self):
        for platform in ("linux", "darwin", "win32"):
            with self.subTest(platform=platform), self.assertRaisesRegex(RuntimeError, "fog_pass"):
                self.build(platform, "packing\nwarning: the shader fog_pass the game asks for does not compile: error\nbuilt\n")

    def test_unrelated_warning_reaches_verification(self):
        with self.assertRaises(StopIteration):
            self.build("linux", "warning: unused shader\nbuilt\n")


if __name__ == "__main__":
    unittest.main()
