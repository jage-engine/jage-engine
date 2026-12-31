from __future__ import annotations

import ast
import json
import os
import shutil
import sys
import unittest
from typing import Any

import jage
from jage import _jage
from test_temp import temp_dir

CLI_OWN_NAMES = ("run", "CliResult", "annotations")


def stub_names(name: str) -> dict[str, set[str]]:
    with open(os.path.join(os.path.dirname(_jage.__file__ or ""), "_jage", name), encoding="utf-8") as f:
        tree = ast.parse(f.read())
    out: dict[str, set[str]] = {"": set()}
    for node in tree.body:
        if isinstance(node, ast.ClassDef):
            out[""].add(node.name)
            out[node.name] = {i.name for i in node.body if isinstance(i, ast.FunctionDef)} | {
                i.target.id for i in node.body if isinstance(i, ast.AnnAssign) and isinstance(i.target, ast.Name)} | {
                t.id for i in node.body if isinstance(i, ast.Assign) for t in i.targets if isinstance(t, ast.Name)}
        elif isinstance(node, ast.FunctionDef):
            out[""].add(node.name)
        elif isinstance(node, ast.Assign):
            out[""].update(t.id for t in node.targets if isinstance(t, ast.Name))
    return out


def public(names: Any) -> set[str]:
    return {n for n in names if not n.startswith("_")}


class Commands(unittest.TestCase):
    def test_every_cli_command_runs_in_process(self) -> None:
        names = [line.split()[0] for line in jage.cli.help().output.splitlines() if line.startswith("  ") and line.strip()]
        self.assertIn("python", names)
        for n in names:
            ident = n.replace("-", "_")
            self.assertTrue(hasattr(jage.cli, ident + "_" if ident in CLI_OWN_NAMES else ident), n)
        r = jage.cli.version()
        self.assertTrue(r.ok)
        self.assertIn(jage.version(), r.output)
        with self.assertRaises(ValueError):
            jage.cli.run("no-such-command")
        # another engine in this process's place would end the interpreter; a build without the engine command (server profile) has nothing to refuse
        for args in (("exec", "7a8b9c0d1e2f", "version"), ("exec", "7a8b9c0d1e2f", "version", "--help")):
            if "engine" not in names:
                with self.assertRaisesRegex(ValueError, "no CLI command engine"):
                    jage.cli.run("engine", *args)
                continue
            with self.assertRaisesRegex(ValueError, "engine exec"):
                jage.cli.run("engine", *args)
            with self.assertRaisesRegex(ValueError, "engine exec"):
                getattr(jage.cli, "engine")(*args)

    def test_help_prints_the_usage_and_runs_nothing(self) -> None:
        with temp_dir("test-surface") as store:
            for flag in ("--help", "-h"):
                r = jage.cli.kv("put", str(store), "key", "value", flag)
                self.assertTrue(r.ok, flag)
                self.assertTrue(r.output.startswith("usage: jage kv "), r.output)
            self.assertEqual(os.listdir(store), [])

    @unittest.skipUnless(hasattr(jage._jage, "editor"), "the build has no editor (server profile)")
    def test_every_editor_command_is_a_method(self) -> None:
        editor: Any = getattr(jage._jage, "editor")
        r = jage.cli.run("edit", "list")
        commands = [line.split()[0] for line in r.output.splitlines() if line and not line.startswith(("usage", " "))]
        for c in commands:
            self.assertTrue(hasattr(editor.Session, c.replace(".", "_").replace("-", "_")), c)
        result = editor.Session().geo_convert(lat=47.0, lon=8.0, height=500.0)
        self.assertIn("ecef", str(result).lower())

    @unittest.skipUnless(hasattr(jage._jage, "editor"), "the build has no editor (server profile)")
    def test_package_commands_start_the_jage_of_this_build(self) -> None:
        # Bug: a package command of the Python surface started the Python interpreter as jage
        editor: Any = getattr(jage._jage, "editor")
        with temp_dir("test-surface-packages") as root:
            before = os.environ.get("JAGE_USER_CACHE_DIR")
            os.environ["JAGE_USER_CACHE_DIR"] = str(root / "user-cache")
            try:
                game = root / "Game"
                game.mkdir()
                (game / "project.json").write_text('{"name": "Game", "documents": []}\n', encoding="utf-8")
                session = editor.Session(str(game))
                with self.assertRaises(jage.JageError) as refused:
                    session.package_remove(name="nothing")
                self.assertIn("nothing is no dependency of the project", str(refused.exception))
                session.close()
            finally:
                if before is None:
                    del os.environ["JAGE_USER_CACHE_DIR"]
                else:
                    os.environ["JAGE_USER_CACHE_DIR"] = before

    def test_build_subsets_noto_sans_sc(self) -> None:
        if jage.profile() == "server":
            self.skipTest("server profile ships no font subsetter")
        repo = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
        candidates = [
            os.path.join(os.environ.get("JAGE_BINARY_ROOT", ""), "share", "jage", "fonts", "NotoSansSC-Regular.otf"),
            os.path.join(os.path.dirname(_jage.__file__ or ""), "..", "..", "share", "jage", "fonts", "NotoSansSC-Regular.otf"),
            os.path.join(repo, "build", "macos-wheel", "share", "jage", "fonts", "NotoSansSC-Regular.otf"),
            os.path.join(repo, "build", "macos-clang", "share", "jage", "fonts", "NotoSansSC-Regular.otf"),
            os.path.join(repo, "engine", "assets", "tests", "fixtures", "font", "Roboto-Regular.ttf"),
        ]
        sc_src = next((p for p in candidates if p and os.path.isfile(p)), "")
        self.assertTrue(bool(sc_src), "no font fixture found for jage.cli.build subset test")
        host = "macos" if sys.platform == "darwin" else "windows" if sys.platform == "win32" else "linux"
        with temp_dir("test-surface-build") as work:
            project = os.path.join(work, "project")
            runtime = os.path.join(work, "runtime")
            out = os.path.join(work, "out")
            os.makedirs(os.path.join(project, "scenes", "main"))
            with open(os.path.join(project, "project.json"), "w", encoding="utf-8") as f:
                f.write('{"format":"jage-project","version":1,"name":"PyFontTest","start_scene":"main"}\n')
            with open(os.path.join(project, "scenes", "main", "scene.json"), "w", encoding="utf-8") as f:
                f.write('{"format":"jage-scene","version":1,"name":"main","entities":[]}\n')
            os.makedirs(os.path.join(runtime, "csharp"))
            os.makedirs(os.path.join(runtime, "fonts"))
            with open(os.path.join(runtime, "runtime.json"), "w", encoding="utf-8") as f:
                version, _, commit = jage.version().rpartition("+")
                f.write(json.dumps({"platform": host, "version": version, "commit": commit}) + "\n")
            with open(os.path.join(runtime, "jage-player"), "wb") as f:
                f.write(b"\x5a" * 1024)
            with open(os.path.join(runtime, "csharp", "Jage.Runtime.dll"), "w", encoding="utf-8") as f:
                f.write("runtime assembly")
            shutil.copyfile(sc_src, os.path.join(runtime, "fonts", "NotoSansSC-Regular.otf"))
            r = jage.cli.run("build", project, "--platform", host, "--runtime", runtime, "--out", out)
            self.assertTrue(r.ok, r.output)
            self.assertIn("fonts: cut NotoSansSC-Regular.otf from ", r.output)
            shipped = ""
            for root_dir, _, filenames in os.walk(out):
                if "NotoSansSC-Regular.otf" in filenames:
                    shipped = os.path.join(root_dir, "NotoSansSC-Regular.otf")
                    break
            self.assertTrue(bool(shipped), "shipped NotoSansSC-Regular.otf not found")
            self.assertLess(os.path.getsize(shipped), 512 * 1024)


class Stubs(unittest.TestCase):
    def test_module_stub_names_every_runtime_name(self) -> None:
        names = stub_names("__init__.pyi")
        bound = public(dir(_jage)) - {"types", "cli", "modules", "editor", "render"}
        self.assertEqual(public(names[""]) - {"TypeLike"}, bound)
        for cls_name in bound:
            obj = getattr(_jage, cls_name)
            if isinstance(obj, type) and not issubclass(obj, BaseException):
                self.assertEqual(public(names.get(cls_name, set())), public(dir(obj)), cls_name)


if __name__ == "__main__":
    unittest.main()
