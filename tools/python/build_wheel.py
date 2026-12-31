#!/usr/bin/env python3
"""Packs <build>/python into a deterministic abi3 wheel. Usage: build_wheel.py <build dir> [--out <dir>] | --self-test"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import platform
import re
import subprocess
import sys
import zipfile

EPOCH = (1980, 1, 1, 0, 0, 0)
# PEP 600: glibc family and the vDSO.
MANYLINUX_LIBS = {"libc.so.6", "libm.so.6", "libpthread.so.0", "libdl.so.2", "librt.so.1", "ld-linux-x86-64.so.2"}


def cache_value(build: str, key: str) -> str:
    cache = os.path.join(build, "CMakeCache.txt")
    if not os.path.isfile(cache):
        cache = os.path.join(os.path.dirname(os.path.abspath(build)), "CMakeCache.txt")
    with open(cache, encoding="utf-8") as f:
        for line in f:
            if line.startswith(key + ":"):
                return line.split("=", 1)[1].strip()
    return ""


def pep440(semver: str) -> str:
    """The PEP 440 public version of MAJOR.MINOR.PATCH[-PRERELEASE]: -dev is .dev0, -alpha.N, -beta.N and -rc.N are aN, bN and rcN."""
    match = re.fullmatch(r"([0-9]+\.[0-9]+\.[0-9]+)(?:-(dev|(?:alpha|beta|rc)\.[0-9]+))?", semver)
    if match is None:
        raise SystemExit(f"build_wheel: {semver} is no SemVer MAJOR.MINOR.PATCH[-dev|-alpha.N|-beta.N|-rc.N]")
    number, pre = match.groups()
    if pre is None:
        return number
    if pre == "dev":
        return number + ".dev0"
    kind, _, n = pre.partition(".")
    return number + {"alpha": "a", "beta": "b", "rc": "rc"}[kind] + n


def wheel_version(semver: str, key: str) -> str:
    """Keep the module identity in the local version so wheels from one engine commit cannot collide."""
    match = re.fullmatch(r"(unknown|[0-9a-f]{12,40})(?:-(m[0-9a-f]{12}))?", key)
    if not match:
        raise SystemExit(f"build_wheel: invalid engine key {key}")
    commit, modules = match.groups()
    local = [] if commit == "unknown" else ["g" + commit]
    if modules:
        local.append(modules)
    return pep440(semver) + ("+" + ".".join(local) if local else "")


def version(build: str) -> str:
    with open(os.path.join(build, "share", "jage", "engine.json"), encoding="utf-8") as f:
        engine = json.load(f)
    return wheel_version(engine["version"], engine["commit"])


def self_test() -> int:
    from itertools import pairwise
    from pathlib import Path
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "ci"))
    from test_temp import temp_dir

    with temp_dir("wheel-metadata") as folder:
        root = Path(folder)
        engine = root / "jage"
        share = engine / "share" / "jage"
        share.mkdir(parents=True)
        (root / "CMakeCache.txt").write_text("CMAKE_OSX_DEPLOYMENT_TARGET:STRING=15.1\n", encoding="utf-8")
        (share / "engine.json").write_text('{"version":"0.2.1-dev","commit":"0123456789ab-mabcdef012345"}', encoding="utf-8")
        if cache_value(str(engine), "CMAKE_OSX_DEPLOYMENT_TARGET") != "15.1" or version(str(engine)) != "0.2.1.dev0+g0123456789ab.mabcdef012345":
            print("build_wheel self-test: a module build lost its deployment target or engine identity")
            return 1
    cases = {"0.2.1": "0.2.1", "0.2.1-dev": "0.2.1.dev0", "0.3.0-rc.2": "0.3.0rc2", "0.3.0-beta.1": "0.3.0b1", "0.3.0-alpha.4": "0.3.0a4"}
    for semver, want in cases.items():
        if pep440(semver) != want:
            print(f"build_wheel self-test: {semver} gives {pep440(semver)}, want {want}")
            return 1
    for key, suffix in (("0123456789ab", "+g0123456789ab"), ("0123456789ab-mabcdef012345", "+g0123456789ab.mabcdef012345"),
                        ("unknown", ""), ("unknown-mabcdef012345", "+mabcdef012345")):
        if wheel_version("0.2.1-dev", key) != "0.2.1.dev0" + suffix:
            print(f"build_wheel self-test: wrong local version for {key}")
            return 1
    order = [pep440(v) for v in ("0.2.1-dev", "0.2.1")]
    for lo, hi in pairwise(order):
        if not _release_below(lo, hi):
            print(f"build_wheel self-test: {lo} must sort below {hi}")
            return 1
    print("build_wheel self-test: module identity, deployment target and PEP 440 prerelease order passed")
    return 0


def _release_below(lo: str, hi: str) -> bool:
    return ".dev" in lo and ".dev" not in hi and lo.split(".dev")[0] == hi


def elf_needs(path: str) -> tuple[set[str], str]:
    """The DT_NEEDED libraries and the newest GLIBC_x.y version the module requires (readelf)."""
    out = subprocess.run(["readelf", "-d", "-V", "--wide", path], check=True, capture_output=True, text=True).stdout
    needed = set(re.findall(r"\(NEEDED\)\s+Shared library: \[([^\]]+)\]", out))
    versions = [tuple(int(x) for x in v.split(".")) for v in re.findall(r"Name: GLIBC_([0-9.]+)", out)]
    newest = max(versions) if versions else (2, 17)
    return needed, ".".join(str(x) for x in newest)


def platform_tag(build: str, module: str) -> str:
    if sys.platform == "darwin":
        target = cache_value(build, "CMAKE_OSX_DEPLOYMENT_TARGET") or "15.0"
        major, _, minor = target.partition(".")
        arch = "arm64" if platform.machine() in ("arm64", "aarch64") else "x86_64"
        return f"macosx_{major}_{minor or '0'}_{arch}"
    if sys.platform == "win32":
        return "win_amd64"
    needed, glibc = elf_needs(module)
    extra = sorted(n for n in needed if n not in MANYLINUX_LIBS)
    if extra:
        print(f"build_wheel: the module links {', '.join(extra)}: tagging linux_x86_64, not manylinux", file=sys.stderr)
        return "linux_" + platform.machine()
    major, minor = glibc.split(".")[:2]
    return f"manylinux_{major}_{minor}_{platform.machine()}"


def record_hash(data: bytes) -> str:
    return "sha256=" + base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("build", nargs="?")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--out", default="dist")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if args.build is None:
        parser.error("a build directory is required")
    build = os.path.abspath(args.build)
    tree = os.path.join(build, "python")
    package = os.path.join(tree, "jage")
    modules = [f for f in os.listdir(package) if f.startswith("_jage.") and f.endswith((".so", ".pyd"))]
    if len(modules) != 1:
        raise SystemExit(f"build_wheel: expected one module jage/_jage.* in {package}, found {modules}")
    module = os.path.join(package, modules[0])
    if ".abi3." not in modules[0] and not modules[0].endswith(".pyd"):
        raise SystemExit(f"build_wheel: {modules[0]} is not a stable-ABI module")
    ver = version(build)
    tag = f"cp312-abi3-{platform_tag(build, module)}"
    dist_info = f"jage-{ver}.dist-info"
    files: list[tuple[str, bytes, bool]] = []
    for top in sorted(os.listdir(tree)):
        base = os.path.join(tree, top)
        if not os.path.isdir(base):
            continue
        for directory, dirs, names in os.walk(base):
            dirs[:] = sorted(d for d in dirs if d != "__pycache__")
            for name in sorted(names):
                if name.endswith((".pyc", ".pdb", ".ilk", ".exp", ".lib")):
                    continue
                path = os.path.join(directory, name)
                rel = os.path.relpath(path, tree).replace(os.sep, "/")
                with open(path, "rb") as f:
                    files.append((rel, f.read(), name.endswith((".so", ".pyd", ".dll", ".dylib"))))
    metadata = (f"Metadata-Version: 2.1\nName: jage\nVersion: {ver}\n"
                "Summary: JAGE's Python surface: worlds, simulations, zero-copy views, snapshots, the generated types and commands\n"
                "Requires-Python: >=3.12\nRequires-Dist: numpy>=1.26\n").encode()
    wheel = f"Wheel-Version: 1.0\nGenerator: jage tools/python/build_wheel.py\nRoot-Is-Purelib: false\nTag: {tag}\n".encode()
    files.append((f"{dist_info}/METADATA", metadata, False))
    files.append((f"{dist_info}/WHEEL", wheel, False))
    files.append((f"{dist_info}/top_level.txt", "".join(sorted({r.split('/')[0] + '\n' for r, _, _ in files if '/' in r and not r.startswith(dist_info)})).encode(), False))
    record = "".join(f"{rel},{record_hash(data)},{len(data)}\n" for rel, data, _ in files) + f"{dist_info}/RECORD,,\n"
    files.append((f"{dist_info}/RECORD", record.encode(), False))
    os.makedirs(args.out, exist_ok=True)
    out = os.path.join(args.out, f"jage-{ver}-{tag}.whl")
    with zipfile.ZipFile(out, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for rel, data, executable in files:
            info = zipfile.ZipInfo(rel, date_time=EPOCH)
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = (0o100755 if executable else 0o100644) << 16
            info.create_system = 3
            z.writestr(info, data)
    print(out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
