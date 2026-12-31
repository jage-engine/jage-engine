"""The tree and the files a gate checks (manual 01, "Gates on another tree"): `<gate> [--root <tree>] [<file or folder> ...]`.

--root names the checked tree; without it the gate checks the engine checkout it lives in. Each further argument narrows the check to
that file or to the files below that folder; a relative path is read from the current directory, else from the tree, and the first
of the two that exists inside the tree counts. A path outside the tree, or one that does not exist, ends the gate with exit 2."""
import pathlib
import sys

SKIP_FOLDERS = {".git", "node_modules", "cache", ".claude"}


def parse(argv, engine_root, flags=("--self-test",)):
    """(root, only): the tree as a resolved path and the set of tree-relative POSIX paths to keep, None for the whole tree."""
    root, wanted, args, i = pathlib.Path(engine_root).resolve(), [], [a for a in argv if a not in flags], 0
    while i < len(args):
        a = args[i]
        if a == "--root" or a.startswith("--root="):
            value = a.split("=", 1)[1] if "=" in a else (args[i + 1] if i + 1 < len(args) else "")
            if not value or not pathlib.Path(value).is_dir():
                print(f"--root needs a folder: {value or '(none)'}", file=sys.stderr)
                sys.exit(2)
            root = pathlib.Path(value).resolve()
            i += 1 if "=" in a else 2
            continue
        if a.startswith("--"):
            print(f"unknown option: {a}", file=sys.stderr)
            sys.exit(2)
        wanted.append(a)
        i += 1
    if not wanted:
        return root, None
    only = set()
    for w in wanted:
        p = pathlib.Path(w)
        candidates = [p] if p.is_absolute() else [pathlib.Path.cwd() / p, root / p]
        existing = [c.resolve() for c in candidates if c.exists()]
        if not existing:
            print(f"{w}: no such file or folder", file=sys.stderr)
            sys.exit(2)
        found = next((c for c in existing if c == root or root in c.parents), None)
        if found is None:
            print(f"{w}: outside the checked tree {root}", file=sys.stderr)
            sys.exit(2)
        only.add(found.relative_to(root).as_posix())
    return root, only


def kept(rel, only):
    """True when the tree-relative path `rel` is one of the named files or lies below a named folder."""
    if only is None:
        return True
    rel = rel.replace("\\", "/")
    return any(o in (".", "") or rel == o or rel.startswith(o + "/") for o in only)


def keep(findings, only):
    """The findings (`path:line: text` or `path: text`) whose path the arguments name."""
    if only is None:
        return findings
    return [f for f in findings if kept(f.split(":", 1)[0], only)]


def walk_dirs(tree, here, dirs):
    """The sorted subfolders of `here` that a gate's os.walk descends into: not .git, node_modules, cache or .claude, not a checkout or
    repository nested in the tree, and not a build tree. A folder named build is a build tree when it is `<tree>/build` or holds a
    CMakeCache.txt; any other one (engine/build is a subsystem) is source and is read."""
    here = pathlib.Path(here)
    keep = []
    for d in dirs:
        if d in SKIP_FOLDERS or (here / d / ".git").exists():
            continue
        if d == "build" and (here == pathlib.Path(tree) or (here / d / "CMakeCache.txt").exists()):
            continue
        keep.append(d)
    return sorted(keep)
