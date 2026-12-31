"""Usage: run.py unit"""

from __future__ import annotations

import os
import site
import sys
import unittest


def preload_sanitizer() -> None:
    """Starts this script again with the sanitizer runtime preloaded (JAGE_PRELOAD, set by the sanitizer presets)."""
    runtime = os.environ.get("JAGE_PRELOAD", "")
    if not runtime:
        return
    if os.environ.get("JAGE_PRELOADED") == "1":
        # loaded into this interpreter; a jage the tests start carries its own runtime and refuses a second one
        for name in ("LD_PRELOAD", "DYLD_INSERT_LIBRARIES"):
            os.environ.pop(name, None)
        return
    env = dict(os.environ, JAGE_PRELOADED="1")
    exe = sys.executable
    if sys.platform == "darwin":
        env["DYLD_INSERT_LIBRARIES"] = runtime
        # Framework Python drops DYLD_ variables in its launcher: exec the Python.app binary directly.
        app = os.path.join(sys.base_prefix, "Resources", "Python.app", "Contents", "MacOS", "Python")
        if os.path.exists(app):
            exe = app
            env["PYTHONPATH"] = os.pathsep.join(p for p in [env.get("PYTHONPATH", "")] + site.getsitepackages() if p)
    else:
        env["LD_PRELOAD"] = runtime
    os.execve(exe, [exe, "-X", "utf8", "-u", os.path.abspath(__file__)] + sys.argv[1:], env)


def main() -> int:
    preload_sanitizer()
    if sys.argv[1:] not in ([], ["unit"]):
        return 2
    if sys.platform == "win32":
        for entry in os.environ.get("JAGE_DLL_DIRS", "").split(";"):
            if entry:
                os.add_dll_directory(entry)
    here = os.path.dirname(os.path.abspath(__file__))
    # the tests' scoped temp folders (tools/ci/test_temp.py)
    sys.path.insert(0, os.path.join(here, "..", "..", "..", "tools", "ci"))
    suite = unittest.defaultTestLoader.discover(here, pattern="test_*.py", top_level_dir=here)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    return 0 if result.wasSuccessful() and result.testsRun > 0 else 1


if __name__ == "__main__":
    sys.exit(main())
