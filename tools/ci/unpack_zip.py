#!/usr/bin/env python3
"""Unpacks a zip archive with its symbolic links and file modes, and checks an unpacked tree's links (manual 01, "Android": the NDK of
tools/ci/android_ndk.sh). A link must be relative and stay inside the tree; the unpacked tree must hold exactly the given number of links,
none of them dangling. Member names that are absolute or climb out with `..` are refused.
Usage: unpack_zip.py <archive> <empty destination> --links N
       unpack_zip.py --check <tree> --links N
       unpack_zip.py --self-test
Exit 1 and one line per finding otherwise."""
import os
import shutil
import stat
import sys
import zipfile
import pathlib
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402


def inside(path):
    """A relative path that does not leave its base."""
    norm = os.path.normpath(path)
    return not os.path.isabs(path) and norm != ".." and not norm.startswith(".." + os.sep)


def unpack(archive, dest):
    """Findings; the tree is complete only when there are none."""
    findings = []
    links = []
    os.makedirs(dest)
    with zipfile.ZipFile(archive) as zf:
        for info in zf.infolist():
            name = info.filename
            if not inside(name) or "\\" in name:
                findings.append(f"{name}: the member name leaves the destination")
                continue
            mode = info.external_attr >> 16
            target = os.path.join(dest, name)
            if stat.S_ISLNK(mode):
                link = zf.read(info).decode("utf-8")
                if not inside(os.path.join(os.path.dirname(name), link)):
                    findings.append(f"{name} -> {link}: the link leaves the tree")
                    continue
                links.append((target, link))
            elif info.is_dir():
                os.makedirs(target, exist_ok=True)
            else:
                os.makedirs(os.path.dirname(target), exist_ok=True)
                with zf.open(info) as src, open(target, "wb") as out:
                    shutil.copyfileobj(src, out, 1 << 20)
                os.chmod(target, (mode & 0o777) or 0o644)
    for target, link in links:
        os.makedirs(os.path.dirname(target), exist_ok=True)
        os.symlink(link, target)
    return findings


def check(tree, expected):
    """Findings for links that dangle or leave the tree, and for a link count other than `expected`."""
    findings = []
    real_root = os.path.realpath(tree)
    count = 0
    for base, dirs, files in os.walk(tree):
        for name in dirs + files:
            path = os.path.join(base, name)
            if not os.path.islink(path):
                continue
            count += 1
            rel = os.path.relpath(path, tree)
            resolved = os.path.realpath(path)
            if os.path.commonpath([real_root, resolved]) != real_root:
                findings.append(f"{rel} -> {os.readlink(path)}: the link leaves the tree")
            elif not os.path.exists(path):
                findings.append(f"{rel} -> {os.readlink(path)}: the link dangles")
    if count != expected:
        findings.append(f"{tree}: {count} symbolic links, the archive has {expected}")
    return findings


def self_test():
    def make(path, members):
        with zipfile.ZipFile(path, "w") as zf:
            for name, kind, data in members:
                info = zipfile.ZipInfo(name)
                info.external_attr = {"file": stat.S_IFREG | 0o644, "exe": stat.S_IFREG | 0o755, "link": stat.S_IFLNK | 0o777}[kind] << 16
                zf.writestr(info, data)

    good = [("ndk/bin/tool", "exe", "#!/bin/sh\nset -eu\n"), ("ndk/lib/libx.so.1", "file", "x"), ("ndk/lib/libx.so", "link", "libx.so.1"),
            ("ndk/share/lib", "link", "../lib")]
    cases = {
        "complete": (good, 2, []),
        "other count": (good, 3, ["2 symbolic links, the archive has 3"]),
        "dangling": (good + [("ndk/lib/gone.so", "link", "missing.so")], 3, ["lib/gone.so -> missing.so: the link dangles"]),
        "link out": (good + [("ndk/lib/up", "link", "../../../etc")], 2, ["ndk/lib/up -> ../../../etc: the link leaves the tree"]),
        "absolute link": (good + [("ndk/lib/abs", "link", "/etc/passwd")], 2, ["ndk/lib/abs -> /etc/passwd: the link leaves the tree"]),
        "member out": (good + [("../evil", "file", "x")], 2, ["../evil: the member name leaves the destination"]),
        "absolute member": (good + [("/tmp/evil", "file", "x")], 2, ["/tmp/evil: the member name leaves the destination"]),
    }
    failures = []
    with temp_dir("unpack-zip") as work:
        for label, (members, links, want) in cases.items():
            archive = os.path.join(work, label + ".zip")
            make(archive, members)
            dest = os.path.join(work, label)
            got = unpack(archive, dest)
            got += [] if got else check(os.path.join(dest, "ndk"), links)
            if not want and got or want and not all(any(w in g for g in got) for w in want):
                failures.append(f"{label}: wanted {want}, got {got}")
        tool = os.path.join(work, "complete", "ndk", "bin", "tool")
        if not os.access(tool, os.X_OK) or os.access(os.path.join(work, "complete", "ndk", "lib", "libx.so.1"), os.X_OK):
            failures.append("complete: the file modes of the archive were not kept")
        if os.readlink(os.path.join(work, "complete", "ndk", "share", "lib")) != "../lib":
            failures.append("complete: the link to a directory was not kept as written")
        # a cached tree whose link was changed after the unpack
        os.symlink(work, os.path.join(work, "complete", "ndk", "lib", "out"))
        got = check(os.path.join(work, "complete", "ndk"), 3)
        if len(got) != 1 or "lib/out -> " not in got[0] or "leaves the tree" not in got[0]:
            failures.append(f"cached tree with a link out: got {got}")
    for line in failures:
        print(line)
    if not failures:
        print(f"unpack_zip self-test: {len(cases)} archives, every finding as expected, modes and links kept")
    return 1 if failures else 0


def main(argv):
    if argv[1:] == ["--self-test"]:
        return self_test()
    if len(argv) == 5 and argv[3] == "--links" and argv[1] != "--check":
        findings = unpack(argv[1], argv[2])
        tops = sorted(os.listdir(argv[2]))
        findings += [] if findings else check(argv[2], int(argv[4]))
        print(f"unpack_zip: {argv[1]} into {argv[2]} ({', '.join(tops)})", file=sys.stderr)
    elif len(argv) == 5 and argv[1] == "--check" and argv[3] == "--links":
        findings = check(argv[2], int(argv[4]))
    else:
        print(__doc__, file=sys.stderr)
        return 2
    for line in findings:
        print(line)
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
