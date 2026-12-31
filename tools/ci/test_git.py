#!/usr/bin/env python3
"""Git on a test's own repository (manual 01, "Git in tests").

Git exports GIT_DIR, GIT_WORK_TREE, GIT_INDEX_FILE and more to the commands of rebase --exec, bisect run and its hooks; a test that
makes a scratch repository and inherits them runs its git commands against the caller's repository. isolated_git() takes every
GIT_ variable out of this process's environment (none is kept: KEEP is empty) and points HOME and GIT_CONFIG_GLOBAL at a scratch
folder whose configuration only turns off automatic maintenance and gc, with GIT_CONFIG_NOSYSTEM=1, so neither the caller's repository nor a user's or machine's configuration reaches the test; the
children the test starts inherit that environment, and the caller's comes back when the block ends. environment() is the same
environment as a dictionary for one child. JAGE_USER_CACHE_DIR and JAGE_USER_DATA_DIR stay as the caller set them,
so the scratch HOME moves neither a test's warm cache nor its data folder. cmake/JageTestGit.cmake and jage/test/git.hpp hold the same rule for CMake scripts and
C++ tests; style_lint.py fails a test that makes a repository without one of the three. Works under python3 -I.
"""
from __future__ import annotations

import contextlib
import os
import pathlib
import sys
from typing import Iterator, Mapping

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402

KEEP: frozenset[str] = frozenset()
GLOBAL_CONFIG = "[maintenance]\n\tauto = false\n[gc]\n\tauto = 0\n"


def is_git_variable(name: str) -> bool:
    return name.upper().startswith("GIT_") and name.upper() not in KEEP


def environment(home: str | os.PathLike[str], base: Mapping[str, str] | None = None) -> dict[str, str]:
    """`base` (default: this process's environment) without its GIT_ variables, HOME and the global configuration in `home`."""
    home = pathlib.Path(home)
    home.mkdir(parents=True, exist_ok=True)
    config = home / ".gitconfig"
    config.write_bytes(GLOBAL_CONFIG.encode("utf-8"))
    env = {k: v for k, v in (os.environ if base is None else base).items() if not is_git_variable(k)}
    env.update(HOME=str(home), GIT_CONFIG_GLOBAL=str(config), GIT_CONFIG_NOSYSTEM="1")
    return env


@contextlib.contextmanager
def isolated_git() -> Iterator[str]:
    """This process's environment for git on a scratch repository while the block runs; yields the scratch HOME."""
    saved = dict(os.environ)
    with temp_dir("git-home") as home:
        os.environ.clear()
        os.environ.update(environment(home, saved))
        try:
            yield home
        finally:
            os.environ.clear()
            os.environ.update(saved)
