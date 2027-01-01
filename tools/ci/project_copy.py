"""The one way a test copies a project (manual 01, "Test layouts"): generated folders and every file a running process owns stay behind."""
from __future__ import annotations

import fnmatch
import os
import pathlib
import shutil

# folders the engine and its tools generate inside a project
GENERATED_FOLDERS = ("cache", "builds", "bin", "obj")
# a folder whose files running processes own: each run's list of the cache entries it used, which the next trim removes
PER_PROCESS_FOLDER = ".used"
# files one running process owns: a derivation-cache hold lock and its gate, the write probe, a write in progress
PER_PROCESS_FILES = (".hold-*.lock", ".holds.lock", ".trim.lock", ".jage-probe-*", "*.tmp-*")


def project_copy_skips(name: str, directory: bool, inside_project: bool = True, with_cache: bool = False) -> bool:
    if directory:
        return name == PER_PROCESS_FOLDER or inside_project and name in GENERATED_FOLDERS and not (with_cache and name == "cache")
    return any(fnmatch.fnmatchcase(name, pattern) for pattern in PER_PROCESS_FILES)


def copy_project(src: str | os.PathLike[str], dst: str | os.PathLike[str], with_cache: bool = False, layout: bool = False) -> pathlib.Path:
    """Copies the project src to dst, which must not exist; with_cache keeps cache/ for a test that needs it warm.

    layout=True copies a folder that holds a project (a player layout, a build output) whole: per-process files stay behind
    everywhere, generated folders only inside a project (a folder with project.json and everything below it)."""
    root = pathlib.Path(src).resolve()

    def inside_project(folder: pathlib.Path) -> bool:
        if not layout:
            return True
        for candidate in (folder, *folder.parents):
            if (candidate / "project.json").is_file():
                return True
            if candidate == root:
                return False
        return False

    def ignore(folder: str, names: list[str]) -> set[str]:
        inside = inside_project(pathlib.Path(folder).resolve())
        return {n for n in names if project_copy_skips(n, os.path.isdir(os.path.join(folder, n)), inside, with_cache)}

    shutil.copytree(src, dst, symlinks=True, ignore=ignore)
    return pathlib.Path(dst)
