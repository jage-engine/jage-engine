#!/usr/bin/env python3
"""Every C# assembly the build declares names no machine path (manual 22): its PDB path and its PDB's documents start with /_/,
and its informational version carries no commit, so an assembly whose sources did not change keeps its bytes from one commit to the
next.

check_assembly_paths.py <folder> [--declared <list>] [<required assembly>...] reads the *.dll files below the folder: the path of
its CodeView debug entry, and every document name of its portable PDB when one lies beside it or is embedded. With --declared,
anywhere after the folder, it reads only the assemblies the list names (one path relative to the folder per line, written by
jage_csharp_assemblies in cmake/JageDotnet.cmake on every configure) and copies of them under the same file name in any case.
Any other *.dll older than the list is a leftover of an earlier build or another branch's build, printed as stale and not read;
one written after the list was built by this build without being declared and exits 2. A path that does not start with /_/ is
printed and the exit code is 1; a required assembly that is missing, a declared one not found under exactly its listed path, an
empty list, or a file that is not read, exits 2. check_assembly_paths.py --self-test <folder> replays those outcomes on copies
of TestGame.dll.
"""

import contextlib
import io
import os
import pathlib
import re
import shutil
import struct
import sys
import zlib

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import test_temp  # noqa: E402


COMMIT_SUFFIX = re.compile(rb"[0-9]\+[0-9a-f]{40}(?![0-9a-f])")


class Unreadable(Exception):
    pass


def pe_debug_entries(data):
    """(type, bytes) of each debug directory entry of a PE file."""
    if data[:2] != b"MZ":
        raise Unreadable("no MZ header")
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe:pe + 4] != b"PE\0\0":
        raise Unreadable("no PE header")
    sections, opt_size = struct.unpack_from("<H", data, pe + 6)[0], struct.unpack_from("<H", data, pe + 20)[0]
    opt = pe + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    dirs = opt + (96 if magic == 0x10B else 112)
    rva, size = struct.unpack_from("<II", data, dirs + 6 * 8)
    table = []
    for i in range(sections):
        s = opt + opt_size + 40 * i
        vsize, vaddr, rsize, raw = struct.unpack_from("<IIII", data, s + 8)
        table.append((vaddr, max(vsize, rsize), raw))

    def offset(r):
        for vaddr, length, raw in table:
            if vaddr <= r < vaddr + length:
                return raw + r - vaddr
        raise Unreadable("RVA 0x%x lies in no section" % r)

    entries = []
    if rva == 0 or size == 0:
        return entries
    at = offset(rva)
    for i in range(size // 28):
        kind, length, _, pointer = struct.unpack_from("<IIII", data, at + 28 * i + 12)
        entries.append((kind, data[pointer:pointer + length]))
    return entries


def compressed(buf, at):
    b = buf[at]
    if b & 0x80 == 0:
        return b, at + 1
    if b & 0xC0 == 0x80:
        return ((b & 0x3F) << 8) | buf[at + 1], at + 2
    return ((b & 0x1F) << 24) | (buf[at + 1] << 16) | (buf[at + 2] << 8) | buf[at + 3], at + 4


def blob(heap, index):
    length, at = compressed(heap, index)
    return heap[at:at + length]


def pdb_documents(pdb):
    """The document names of a portable PDB."""
    if pdb[:4] != b"BSJB":
        raise Unreadable("no portable PDB metadata")
    version_length = struct.unpack_from("<I", pdb, 12)[0]
    at = 16 + version_length
    count = struct.unpack_from("<H", pdb, at + 2)[0]
    at += 4
    streams = {}
    for _ in range(count):
        offset, size = struct.unpack_from("<II", pdb, at)
        end = pdb.index(b"\0", at + 8)
        streams[pdb[at + 8:end].decode("ascii")] = pdb[offset:offset + size]
        at = (end + 4) & ~3
    tables, blobs = streams.get("#~"), streams.get("#Blob", b"")
    if tables is None:
        raise Unreadable("no #~ stream")
    heap_sizes = tables[6]
    valid = struct.unpack_from("<Q", tables, 8)[0]
    if valid & ((1 << 0x30) - 1):
        raise Unreadable("type system tables in a standalone PDB")
    rows = {}
    at = 24
    for t in range(64):
        if valid >> t & 1:
            rows[t] = struct.unpack_from("<I", tables, at)[0]
            at += 4
    guid_size = 4 if heap_sizes & 0x02 else 2
    blob_size = 4 if heap_sizes & 0x04 else 2
    names = []
    for _ in range(rows.get(0x30, 0)):
        name = struct.unpack_from("<I" if blob_size == 4 else "<H", tables, at)[0]
        at += blob_size * 2 + guid_size * 2
        raw = blob(blobs, name)
        if not raw:
            continue
        separator, parts, i = raw[:1] if raw[0] else b"", [], 1
        while i < len(raw):
            part, i = compressed(raw, i)
            parts.append(blob(blobs, part) if part else b"")
        names.append(separator.join(parts).decode("utf-8", "replace"))
    return names


def assembly_paths(dll):
    """(where, path) of the CodeView PDB path and every PDB document of one assembly."""
    data = dll.read_bytes()
    found, pdb = [], None
    for kind, entry in pe_debug_entries(data):
        if kind == 2 and entry[:4] == b"RSDS":
            found.append(("pdb path", entry[24:].split(b"\0", 1)[0].decode("utf-8", "replace")))
        elif kind == 17 and entry[:4] == b"MPDB":
            pdb = zlib.decompress(entry[8:], -15)
    beside = dll.with_suffix(".pdb")
    if pdb is None and beside.exists():
        pdb = beside.read_bytes()
    if pdb is not None:
        found += [("document", name) for name in pdb_documents(pdb)]
    return found if found else None


def main(argv):
    usage = "usage: check_assembly_paths.py <folder> [--declared <list>] [<required assembly>...] | --self-test <folder>\n"
    if len(argv) < 2:
        sys.stderr.write(usage)
        return 2
    if argv[1] == "--self-test":
        if len(argv) != 3:
            sys.stderr.write(usage)
            return 2
        return self_test(pathlib.Path(argv[2]))
    folder = pathlib.Path(argv[1])
    rest = argv[2:]
    declared = None
    if "--declared" in rest:
        at = rest.index("--declared")
        if at + 1 >= len(rest):
            sys.stderr.write(usage)
            return 2
        listing = rest[at + 1]
        try:
            declared = {line.strip() for line in pathlib.Path(listing).read_text(encoding="utf-8").splitlines() if line.strip()}
            listed_ns = os.stat(listing).st_mtime_ns
        except OSError as e:
            sys.stderr.write("the declared list %s is not read: %s\n" % (listing, e))
            return 2
        rest = rest[:at] + rest[at + 2:]
        if not declared:
            sys.stderr.write("the declared list %s names no assembly\n" % listing)
            return 2
    names = {pathlib.PurePosixPath(name).name.casefold() for name in declared} if declared is not None else set()
    read, bad, stale, undeclared, found = [], [], [], [], set()
    for dll in sorted(folder.rglob("*.dll")):
        rel = dll.relative_to(folder).as_posix()
        if declared is not None:
            if rel in declared:
                found.add(rel)
            elif dll.name.casefold() not in names:
                (undeclared if dll.stat().st_mtime_ns > listed_ns else stale).append(rel)
                continue
        try:
            paths = assembly_paths(dll)
        except (Unreadable, struct.error, ValueError, IndexError, zlib.error) as e:
            sys.stderr.write("%s: not read: %s\n" % (dll, e))
            return 2
        if paths is None:
            continue
        read.append(dll.name)
        bad += ["%s: %s %s" % (rel, where, p) for where, p in paths if not p.startswith("/_/")]
        commit = COMMIT_SUFFIX.search(dll.read_bytes())
        if commit:
            bad.append("%s: the informational version carries the commit %s" % (rel, commit.group(0)[2:14].decode()))
    absent = sorted(declared - found) if declared is not None else []
    if absent:
        sys.stderr.write("declared but not below %s under exactly that path: %s\n" % (folder, ", ".join(absent)))
        return 2
    if undeclared:
        sys.stderr.write("built after the declared list but not declared, add jage_csharp_assemblies or configure again: %s\n" % ", ".join(undeclared))
        return 2
    missing = [name for name in rest if name not in read]
    if missing:
        sys.stderr.write("no assembly with a PDB path named %s below %s\n" % (", ".join(missing), folder))
        return 2
    for rel in stale:
        print("stale, not declared by this build, not read: %s" % rel)
    for line in bad:
        print(line)
    print("check_assembly_paths: %d assemblies, %d machine paths or commits, %d stale" % (len(read), len(bad), len(stale)))
    return 1 if bad else 0


def with_machine_path(src, dst):
    """A copy of an assembly whose CodeView PDB path starts with /m/ instead of /_/."""
    data = bytearray(src.read_bytes())
    at = data.index(b"RSDS") + 24
    if data[at:at + 3] != b"/_/":
        raise Unreadable("%s: the CodeView PDB path does not start with /_/" % src)
    data[at:at + 3] = b"/m/"
    dst.write_bytes(bytes(data))


def with_commit(src, dst):
    """A copy of an assembly that carries a version with a commit, as Source Link writes it."""
    dst.write_bytes(src.read_bytes() + b"1.0.0+" + b"0123456789abcdef0123456789abcdef01234567")


def self_test(bin_folder):
    """Each outcome: a stale leftover, a late --declared, a declared machine path, a commit in the version, an absent or miscased entry, an empty list, an
    undeclared assembly older and one newer than the list."""
    game = bin_folder / "TestGame.dll"
    if not game.is_file():
        sys.stderr.write("self-test: %s is not built\n" % game)
        return 2
    failures, cases = [], []
    with test_temp.temp_dir("assembly-paths") as root:
        def case(label, files, listed, args, code, text, newer=()):
            cases.append(label)
            folder = root / label
            folder.mkdir()
            for name, machine in files:
                (with_machine_path if machine is True else with_commit if machine == "commit" else shutil.copyfile)(game, folder / name)
            listing = root / (label + ".txt")
            listing.write_text("".join(name + "\n" for name in listed), encoding="utf-8")
            listed_ns = os.stat(listing).st_mtime_ns
            for name, _ in files:
                at = listed_ns + (10 if name in newer else -10) * 1_000_000_000
                os.utime(folder / name, ns=(at, at))
            out = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                got = main(["check_assembly_paths.py", str(folder)] + [str(listing) if a is None else a for a in args])
            if got != code or text not in out.getvalue():
                failures.append("%s: exit %d, expected %d with %r: %s" % (label, got, code, text, out.getvalue().strip()))

        leftover = [("TestGame.dll", False), ("Leftover.dll", True)]
        case("stale", leftover, ["TestGame.dll"], ["--declared", None, "TestGame.dll"], 0, "1 stale")
        case("declared-late", leftover, ["TestGame.dll"], ["TestGame.dll", "--declared", None], 0, "not read: Leftover.dll")
        case("declared-machine", [("TestGame.dll", True)], ["TestGame.dll"], ["--declared", None], 1, "TestGame.dll: pdb path /m/")
        case("declared-commit", [("TestGame.dll", "commit")], ["TestGame.dll"], ["--declared", None], 1, "TestGame.dll: the informational version carries the commit 0123456789ab")
        case("declared-absent", [("TestGame.dll", False)], ["TestGame.dll", "Absent.dll"], ["--declared", None], 2, "Absent.dll")
        case("declared-case", [("TestGame.dll", False)], ["testgame.dll"], ["--declared", None], 2, "testgame.dll")
        case("declared-empty", [("TestGame.dll", False)], [], ["--declared", None], 2, "names no assembly")
        built = [("TestGame.dll", False), ("Undeclared.dll", False)]
        case("undeclared-older", built, ["TestGame.dll"], ["--declared", None], 0, "not read: Undeclared.dll")
        case("undeclared-newer", built, ["TestGame.dll"], ["--declared", None], 2, "add jage_csharp_assemblies or configure again: Undeclared.dll", ("Undeclared.dll",))
    for line in failures:
        print(line)
    print("check_assembly_paths self-test: %s, %d cases" % ("failed" if failures else "ok", len(cases)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
