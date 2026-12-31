#!/usr/bin/env python3
"""Verify fetched dependencies under JAGE_DEPS_DIR keep their exact content hashes and no link or build rule targets _deps (manual 01, "Dependency downloads").
One line per finding, exit 1:
  - every row (<algo>\\t<hash>\\t<relpath>) in <build>/deps-manifest.txt must exist under JAGE_DEPS_DIR and match its SHA-256 or SHA-512 digest;
  - <build>/share/jage/fonts and every file inside it must be regular (never a symlink into _deps);
  - <build>/share/jage/shader-dependencies and every file inside it must be regular (never a symlink into _deps);
  - <build>/share/jage/blender/jage_bridge and every file inside it must be regular (never a symlink into the source tree);
  - when <source dir> is given, no __pycache__ directory may exist under <source dir>/tools/blender;
  - when <build>/build.ninja exists, no non-phony build output may resolve inside JAGE_DEPS_DIR.
Usage: check_deps_untouched.py <build dir> <deps dir> [source dir] | --self-test."""
from __future__ import annotations

import hashlib
import os
import pathlib
import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402


def is_under(path: pathlib.Path, root: pathlib.Path) -> bool:
    try:
        path.relative_to(root)
        return True
    except ValueError:
        return False


def digest_file(path: pathlib.Path, algo: str) -> str:
    h = hashlib.new(algo.lower())
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def resolve_ninja_output(build_dir: pathlib.Path, token: str) -> pathlib.Path:
    raw = pathlib.Path(token)
    p = raw if raw.is_absolute() else (build_dir / raw)
    # resolve the parent directory too so a directory symlink to _deps is caught even before the file exists
    try:
        return p.resolve()
    except OSError:
        return (p.parent.resolve() / p.name)


def iter_ninja_outputs(ninja_file: pathlib.Path):
    lines = ninja_file.read_text(encoding="utf-8", errors="replace").splitlines()
    i = 0
    while i < len(lines):
        line = lines[i]
        i += 1
        while line.endswith("$") and i < len(lines):
            line = line[:-1] + lines[i].lstrip()
            i += 1
        if not line.startswith("build "):
            continue
        rest = line[6:]
        colon = -1
        j = 0
        while j < len(rest):
            if rest[j] == "$" and j + 1 < len(rest):
                j += 2
                continue
            if rest[j] == ":":
                colon = j
                break
            j += 1
        if colon < 0:
            continue
        rhs = rest[colon + 1:].lstrip()
        rule = rhs.split(None, 1)[0] if rhs else ""
        if rule == "phony":
            continue
        lhs = rest[:colon]
        tokens, cur, k = [], [], 0
        while k < len(lhs):
            ch = lhs[k]
            if ch == "$" and k + 1 < len(lhs):
                nxt = lhs[k + 1]
                if nxt in (" ", ":", "$"):
                    cur.append(nxt)
                    k += 2
                    continue
                if nxt == "{":
                    end = lhs.find("}", k + 2)
                    if end > k:
                        cur.append(lhs[k:end + 1])
                        k = end + 1
                        continue
            if ch.isspace() or ch == "|":
                if cur:
                    tokens.append("".join(cur))
                    cur = []
            else:
                cur.append(ch)
            k += 1
        if cur:
            tokens.append("".join(cur))
        for tok in tokens:
            if tok.startswith("${cmake_ninja_workdir}"):
                tok = tok[len("${cmake_ninja_workdir}"):]
            if tok and "$" not in tok:
                yield tok


def ninja_escape_path(path: str) -> str:
    return path.replace("$", "$$").replace(" ", "$ ").replace(":", "$:")


def check_build(build_dir: pathlib.Path, deps_dir: pathlib.Path, source_dir: pathlib.Path | None = None) -> list[str]:
    findings: list[str] = []
    manifest = build_dir / "deps-manifest.txt"
    if not manifest.is_file():
        return [f"missing dependency manifest: {manifest}"]
    rows = [line for line in manifest.read_text(encoding="utf-8").splitlines() if line.strip()]
    if not rows:
        findings.append(f"dependency manifest is empty: {manifest}")
    for row in rows:
        parts = row.split("\t")
        if len(parts) != 3:
            findings.append(f"malformed dependency manifest row: {row}")
            continue
        algo, want, rel = parts
        target = deps_dir / rel
        if not target.exists():
            findings.append(f"missing fetched dependency file: {rel} ({target})")
            continue
        if algo == "DIR":
            if not target.is_dir() or not any(target.iterdir()):
                findings.append(f"empty fetched dependency directory: {rel} ({target})")
        elif algo in ("SHA256", "SHA512"):
            if not target.is_file():
                findings.append(f"fetched dependency path is not a file: {rel} ({target})")
                continue
            got = digest_file(target, algo)
            if got != want.lower():
                findings.append(f"modified fetched dependency file: {rel}: {algo} {got}, expected {want.lower()}")
        else:
            findings.append(f"unknown hash algorithm {algo} for {rel}")

    fonts_dir = build_dir / "share" / "jage" / "fonts"
    if os.path.islink(fonts_dir):
        findings.append(f"build font directory is a symlink into dependencies: {fonts_dir} -> {os.readlink(fonts_dir)}")
    elif fonts_dir.is_dir():
        for entry in sorted(fonts_dir.iterdir()):
            if os.path.islink(entry):
                findings.append(f"build font file is a symlink into dependencies: {entry} -> {os.readlink(entry)}")

    shader_deps_dir = build_dir / "share" / "jage" / "shader-dependencies"
    if os.path.islink(shader_deps_dir):
        findings.append(f"build shader dependency directory is a symlink into dependencies: {shader_deps_dir} -> {os.readlink(shader_deps_dir)}")
    elif shader_deps_dir.is_dir():
        for entry in sorted(shader_deps_dir.rglob("*")):
            if os.path.islink(entry):
                findings.append(f"build shader dependency file is a symlink into dependencies: {entry} -> {os.readlink(entry)}")

    bridge_dir = build_dir / "share" / "jage" / "blender" / "jage_bridge"
    if os.path.islink(bridge_dir):
        findings.append(f"build Blender bridge directory is a symlink: {bridge_dir} -> {os.readlink(bridge_dir)}")
    elif bridge_dir.is_dir():
        for entry in sorted(bridge_dir.iterdir()):
            if os.path.islink(entry):
                findings.append(f"build Blender bridge file is a symlink: {entry} -> {os.readlink(entry)}")

    if source_dir is not None:
        blender_src = source_dir / "tools" / "blender"
        if blender_src.is_dir():
            for cache_dir in sorted(blender_src.rglob("__pycache__")):
                findings.append(f"bytecode cache written into source tree: {cache_dir}")

    ninja_file = build_dir / "build.ninja"
    if ninja_file.is_file():
        resolved_deps = deps_dir.resolve()
        for tok in iter_ninja_outputs(ninja_file):
            rp = resolve_ninja_output(build_dir, tok)
            if is_under(rp, resolved_deps):
                findings.append(f"build.ninja output resolves inside JAGE_DEPS_DIR: {tok} -> {rp}")
    return findings


def self_test() -> int:
    with temp_dir("deps-untouched") as tmp:
        root = pathlib.Path(tmp)
        deps = root / "deps"
        fonts_deps = deps / "fonts-1"
        fonts_deps.mkdir(parents=True)
        font_bytes = b"font-bytes-original"
        font_sha = hashlib.sha256(font_bytes).hexdigest()
        (fonts_deps / "NotoSansJP-Regular.otf").write_bytes(font_bytes)
        (deps / "slang" / "include").mkdir(parents=True)
        slang_bytes = b"// header\n"
        slang_sha = hashlib.sha256(slang_bytes).hexdigest()
        (deps / "slang" / "include" / "slang.h").write_bytes(slang_bytes)

        manifest_text = f"SHA256\t{font_sha}\tfonts-1/NotoSansJP-Regular.otf\nSHA256\t{slang_sha}\tslang/include/slang.h\n"

        # 1. Clean build tree: real share/jage/fonts dir, regular copies, matching hashes
        ok_build = root / "ok-build"
        ok_fonts = ok_build / "share" / "jage" / "fonts"
        ok_fonts.mkdir(parents=True)
        (ok_fonts / "NotoSansJP-Regular.otf").write_bytes(font_bytes)
        (ok_build / "deps-manifest.txt").write_text(manifest_text, encoding="utf-8")
        (ok_build / "build.ninja").write_text(
            "build share/jage/fonts/Roboto-Regular.ttf: CUSTOM_COMMAND src/Roboto-Regular.ttf\n"
            "build phony_dep: phony ../deps/fonts-1/NotoSansJP-Regular.otf\n",
            encoding="utf-8",
        )
        got = check_build(ok_build, deps)
        if got:
            print(f"self-test clean build failed unexpectedly: {got}")
            return 1

        # 2. Missing fetched file fails and names the file
        (fonts_deps / "NotoSansJP-Regular.otf").unlink()
        got = check_build(ok_build, deps)
        if not any("missing fetched dependency file: fonts-1/NotoSansJP-Regular.otf" in f for f in got):
            print(f"self-test did not report missing dependency file: {got}")
            return 1

        # 3. Modified fetched file in place fails and names the file with hash mismatch
        (fonts_deps / "NotoSansJP-Regular.otf").write_bytes(b"font-bytes-tampered")
        got = check_build(ok_build, deps)
        if not any("modified fetched dependency file: fonts-1/NotoSansJP-Regular.otf" in f for f in got):
            print(f"self-test did not report modified dependency file: {got}")
            return 1
        (fonts_deps / "NotoSansJP-Regular.otf").write_bytes(font_bytes)

        # 4. Direct ninja output into _deps fails
        bad_ninja = root / "bad-ninja"
        bad_ninja.mkdir(parents=True)
        (bad_ninja / "deps-manifest.txt").write_text(manifest_text, encoding="utf-8")
        (bad_ninja / "build.ninja").write_text(
            f"build {ninja_escape_path(fonts_deps.as_posix())}/Roboto-Regular.ttf: CUSTOM_COMMAND src/Roboto-Regular.ttf\n",
            encoding="utf-8",
        )
        got = check_build(bad_ninja, deps)
        if not any("build.ninja output resolves inside JAGE_DEPS_DIR" in f for f in got):
            print(f"self-test did not catch direct _deps ninja output: {got}")
            return 1

        # 4b. A Windows drive-letter output reads back whole, on every platform
        drive_ninja = root / "drive-ninja"
        drive_ninja.mkdir(parents=True)
        drive_out = "C:/jage build/_deps/fonts-1/Roboto-Regular.ttf"
        (drive_ninja / "build.ninja").write_text(
            f"build {ninja_escape_path(drive_out)}: CUSTOM_COMMAND src/Roboto-Regular.ttf\n",
            encoding="utf-8",
        )
        got_outputs = list(iter_ninja_outputs(drive_ninja / "build.ninja"))
        if got_outputs != [drive_out]:
            print(f"self-test did not read a drive-letter ninja output whole: {got_outputs}")
            return 1

        # 4c. A direct ninja output into a _deps path with a space fails
        space_deps = root / "deps with space"
        (space_deps / "fonts-1").mkdir(parents=True)
        (space_deps / "fonts-1" / "NotoSansJP-Regular.otf").write_bytes(font_bytes)
        (space_deps / "slang" / "include").mkdir(parents=True)
        (space_deps / "slang" / "include" / "slang.h").write_bytes(slang_bytes)
        space_ninja = root / "space-ninja"
        space_ninja.mkdir(parents=True)
        (space_ninja / "deps-manifest.txt").write_text(manifest_text, encoding="utf-8")
        (space_ninja / "build.ninja").write_text(
            f"build {ninja_escape_path((space_deps / 'fonts-1').as_posix())}/Roboto-Regular.ttf: CUSTOM_COMMAND src/Roboto-Regular.ttf\n",
            encoding="utf-8",
        )
        got = check_build(space_ninja, space_deps)
        if not any("build.ninja output resolves inside JAGE_DEPS_DIR" in f for f in got):
            print(f"self-test did not catch a _deps ninja output with a space: {got}")
            return 1

        # 5. Per-file symlink inside share/jage/fonts fails where symlinks are supported
        bad_file_link = root / "bad-file-link"
        (bad_file_link / "share" / "jage" / "fonts").mkdir(parents=True)
        try:
            os.symlink(fonts_deps / "NotoSansJP-Regular.otf", bad_file_link / "share" / "jage" / "fonts" / "NotoSansJP-Regular.otf")
            made_file_link = True
        except OSError:
            made_file_link = False
        if made_file_link:
            (bad_file_link / "deps-manifest.txt").write_text(manifest_text, encoding="utf-8")
            got = check_build(bad_file_link, deps)
            if not any("build font file is a symlink into dependencies" in f for f in got):
                print(f"self-test did not catch per-file symlink: {got}")
                return 1

        # 6. Directory symlink share/jage/fonts -> deps/fonts-1 fails both checks where symlinks are supported
        bad_link = root / "bad-link"
        (bad_link / "share" / "jage").mkdir(parents=True)
        try:
            os.symlink(fonts_deps, bad_link / "share" / "jage" / "fonts")
            made_link = True
        except OSError:
            made_link = False
        if made_link:
            (bad_link / "deps-manifest.txt").write_text(manifest_text, encoding="utf-8")
            (bad_link / "build.ninja").write_text(
                "build share/jage/fonts/Roboto-Regular.ttf: CUSTOM_COMMAND src/Roboto-Regular.ttf\n",
                encoding="utf-8",
            )
            got = check_build(bad_link, deps)
            if not any("build font directory is a symlink into dependencies" in f for f in got):
                print(f"self-test did not catch directory symlink: {got}")
                return 1
            if not any("build.ninja output resolves inside JAGE_DEPS_DIR" in f for f in got):
                print(f"self-test did not catch symlinked ninja output: {got}")
                return 1
        # 6b. A file link inside share/jage/shader-dependencies fails where symlinks are supported
        bad_dep_link = root / "bad-dep-link"
        (bad_dep_link / "share" / "jage" / "shader-dependencies" / "fidelityfx").mkdir(parents=True)
        try:
            os.symlink(deps / "slang" / "include" / "slang.h", bad_dep_link / "share" / "jage" / "shader-dependencies" / "fidelityfx" / "slang.h")
            made_dep_link = True
        except OSError:
            made_dep_link = False
        if made_dep_link:
            (bad_dep_link / "deps-manifest.txt").write_text(manifest_text, encoding="utf-8")
            got = check_build(bad_dep_link, deps)
            if not any("build shader dependency file is a symlink into dependencies" in f for f in got):
                print(f"self-test did not catch a symlink in the shader dependencies: {got}")
                return 1
        # 7. Blender bridge symlink and source-tree __pycache__ under tools/blender both fail
        src_root = root / "src"
        (src_root / "tools" / "blender" / "jage_bridge").mkdir(parents=True)
        (src_root / "tools" / "blender" / "jage_bridge" / "__init__.py").write_text("# bridge\n", encoding="utf-8")
        got = check_build(ok_build, deps, src_root)
        if got:
            print(f"self-test clean source tree failed unexpectedly: {got}")
            return 1
        (src_root / "tools" / "blender" / "jage_bridge" / "__pycache__").mkdir()
        got = check_build(ok_build, deps, src_root)
        if not any("bytecode cache written into source tree" in f for f in got):
            print(f"self-test did not catch __pycache__ under tools/blender: {got}")
            return 1
        (src_root / "tools" / "blender" / "jage_bridge" / "__pycache__").rmdir()
        bad_bridge = root / "bad-bridge"
        (bad_bridge / "share" / "jage" / "blender").mkdir(parents=True)
        try:
            os.symlink(src_root / "tools" / "blender" / "jage_bridge", bad_bridge / "share" / "jage" / "blender" / "jage_bridge")
            made_bridge_link = True
        except OSError:
            made_bridge_link = False
        if made_bridge_link:
            (bad_bridge / "deps-manifest.txt").write_text(manifest_text, encoding="utf-8")
            got = check_build(bad_bridge, deps, src_root)
            if not any("build Blender bridge directory is a symlink" in f for f in got):
                print(f"self-test did not catch symlinked Blender bridge: {got}")
                return 1
    print("deps_untouched self-test: ok")
    return 0


def main() -> int:
    if len(sys.argv) == 2 and sys.argv[1] == "--self-test":
        return self_test()
    if len(sys.argv) not in (3, 4):
        print("usage: check_deps_untouched.py <build dir> <deps dir> [source dir] | --self-test")
        return 2
    source_dir = pathlib.Path(sys.argv[3]) if len(sys.argv) == 4 else None
    findings = check_build(pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), source_dir)
    for line in findings:
        print(line)
    if findings:
        return 1
    print("deps untouched: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
