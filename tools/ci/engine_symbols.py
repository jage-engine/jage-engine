#!/usr/bin/env python3
"""The PDBs of the programs a Windows engine package holds, kept in its symbols package (manual 28, "A crash report of the engine's own programs").

engine_symbols.py collect <install> <build> <out>  puts the PDB of every program in the install's bin/ and player/ below <out>, in the folder the
                                                   program has in the engine, as a hard link where the volume allows one; a PDB that names a folder of
                                                   this machine is refused, since two build folders then give two programs
engine_symbols.py check <feed>                     reads each full Windows engine package of a folder feed and its symbols package: every program names one PDB,
                                                   without a folder, and the symbols package holds it with the program's GUID and age; no PDB of
                                                   a native program lies in the engine's bin/ or player/. Prints the size of each PDB, as it is and packed
engine_symbols.py --self-test                      the same on programs and PDBs made here, on every platform
A PDB counts by the GUID in its info stream and the age in its debug stream, never by its name. Prints one line per finding and exits 1 when there is one.
"""
import os
import re
import shutil
import struct
import sys
import zipfile
from pathlib import Path, PurePosixPath

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_windows_build import MSF_MAGIC, Image, machine_roots, pdb_identity  # noqa: E402
from pdb_paths import Malformed, named_under  # noqa: E402

MB = 1_000_000
ENDING = ".jageexport"


def is_ours(name):
    """In a folder the engine's own programs are linked into. A dotnet/ is Microsoft's: its SDK ships a native PDB (libnethost.pdb), its runtime a program (createdump.exe)."""
    return name.startswith(("bin/", "player/")) and "/dotnet/" not in name


def is_program(name):
    return is_ours(name) and name.lower().endswith(".exe")


def named_pdb(name, image):
    """((PDB name, GUID bytes, age), "") a program names, or (None, what is wrong)."""
    try:
        entries = image.codeview()
    except (ValueError, struct.error) as e:
        return None, f"{name} is no program this check reads: {e}"
    if not entries:
        return None, f"{name} names no PDB: it was linked without /DEBUG"
    if len(entries) > 1:
        return None, f"{name} names {len(entries)} PDBs, not one: {', '.join(e[0] for e in entries)}"
    if any(c in entries[0][0] for c in "/\\:"):
        return None, f"{name} names its PDB with a folder: {entries[0][0]}"
    return entries[0], ""


def told(guid, age):
    return f"{guid.hex()} age {age}"


def difference(source, guid, age):
    """Why the open file or path `source` is not the PDB with this identity; empty when it is."""
    try:
        found = pdb_identity(source)
    except (ValueError, struct.error, zipfile.BadZipFile) as e:
        return f"is no PDB this check reads: {e}"
    return "" if found == (guid, age) else f"is the PDB of another link: it has {told(*found)}, the program names {told(guid, age)}"


def candidates(build, name, pdb):
    """Where the build leaves the PDB of the program the engine has at `name` (cli/CMakeLists.txt, engine/player/CMakeLists.txt)."""
    if name.startswith("bin/"):
        return [build / "cli" / "install-bin" / pdb, build / "cli" / pdb]
    return [build / PurePosixPath(name).parent / "symbols" / pdb]


def build_folders(build):
    """This build's folder, the source tree and the dependency folder as its CMake cache names them, and the user's own folders, each also as CMake writes it into an object's name."""
    out = [str(build)]
    cache = build / "CMakeCache.txt"
    if cache.is_file():
        for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
            key, _, value = line.partition("=")
            if key.partition(":")[0] in ("CMAKE_HOME_DIRECTORY", "CMAKE_CACHEFILE_DIR", "JAGE_DEPS_DIR") and value and value not in out:
                out.append(value)
    out = machine_roots(out)
    return out + [mangled for mangled in (re.sub(r"[: ]", "_", root) for root in out) if mangled not in out]


def folders_named(source, roots):
    """What is wrong with the folders the PDB at `source` names; empty when it names none of roots."""
    try:
        found = named_under(source.read_bytes(), roots)
    except Malformed as e:
        return f"is no PDB this check reads: {e}"
    return f"names {len(found)} paths of this machine, so another build folder gives another program: {', '.join(p[:200] for p in found[:8])}" if found else ""


def collect(install, build, out):
    findings, kept = [], []
    roots = build_folders(build)
    programs = sorted(n for n in (p.relative_to(install).as_posix() for p in install.rglob("*") if p.is_file()) if is_program(n))
    if "bin/jage.exe" not in programs:
        findings.append(f"{install} holds no bin/jage.exe")
    for name in programs:
        try:
            image = Image(install / name)
        except (ValueError, struct.error) as e:
            findings.append(f"{name} is no program this check reads: {e}")
            continue
        entry, wrong = named_pdb(name, image)
        if entry is None:
            findings.append(wrong)
            continue
        pdb, guid, age = entry
        places = candidates(build, name, pdb)
        reasons = [(p, difference(p, guid, age) if p.is_file() else "is not there") for p in places]
        source = next((p for p, why in reasons if not why), None)
        if source is None:
            findings += [f"{name} names {pdb}, but {p} {why}" for p, why in reasons]
            continue
        if why := folders_named(source, roots):
            findings.append(f"{source} {why}")
        target = out / PurePosixPath(name).parent / pdb
        target.parent.mkdir(parents=True, exist_ok=True)
        # never written through: an earlier one may be a link to the build's own file
        target.unlink(missing_ok=True)
        try:
            os.link(source, target)
        except OSError:
            shutil.copyfile(source, target)
        kept.append(target)
    return findings, f"{len(kept)} PDBs of {', '.join(programs)}, {sum(p.stat().st_size for p in kept) / MB:.1f} MB"


def full_packages(feed):
    """The full Windows engine packages of a folder feed: no core, no part, no debug files."""
    return sorted(p for p in feed.iterdir() if p.suffix == ENDING and p.name.startswith("engine-windows-") and "-core-" not in p.name)


def check_package(package):
    symbols = package.with_name("engine-symbols-" + package.name.removeprefix("engine-"))
    if not symbols.is_file():
        return [f"{package.name} has no symbols package {symbols.name} beside it"], []
    findings, lines = [], []
    with zipfile.ZipFile(package) as engine, zipfile.ZipFile(symbols) as debug:
        programs = []
        for member in sorted(engine.namelist()):
            name = member.removeprefix("engine/")
            if is_program(name):
                programs.append((name, member))
            elif is_ours(name) and name.lower().endswith(".pdb"):
                # the PDB of a C# assembly is another format
                with engine.open(member) as f:
                    if f.read(len(MSF_MAGIC)) == MSF_MAGIC:
                        findings.append(f"{package.name} holds {name}, the debug file of a native program: it belongs in {symbols.name} alone")
        if "bin/jage.exe" not in [name for name, _ in programs]:
            findings.append(f"{package.name} holds no bin/jage.exe")
        held = {i.filename: i for i in debug.infolist()}
        for name, member in programs:
            try:
                image = Image(PurePosixPath(name), engine.read(member))
            except (ValueError, struct.error) as e:
                findings.append(f"{name} is no program this check reads: {e}")
                continue
            entry, wrong = named_pdb(name, image)
            if entry is None:
                findings.append(wrong)
                continue
            pdb, guid, age = entry
            at = f"symbols/{PurePosixPath(name).parent}/{pdb}"
            if at not in held:
                findings.append(f"{name} names {pdb}, but {symbols.name} holds no {at}")
                continue
            with debug.open(at) as f:
                why = difference(f, guid, age)
            if why:
                findings.append(f"{name} names {pdb}, but {at} in {symbols.name} {why}")
            lines.append(f"{at}: {held[at].file_size / MB:.1f} MB, {held[at].compress_size / MB:.1f} packed, {told(guid, age)}")
        lines.append(f"{symbols.name}: {symbols.stat().st_size / MB:.1f} MB; {package.name}: {package.stat().st_size / MB:.1f} MB")
    return findings, lines


def check(feed):
    packages = full_packages(feed)
    findings, lines = [] if packages else [f"{feed} holds no full engine package for Windows"], []
    for package in packages:
        wrong, said = check_package(package)
        findings += wrong
        lines += said
    return findings, lines


def made_program(entries):
    """A PE32+ image of one section with a debug directory of these (PDB name, GUID, age) entries."""
    rows, body, at = b"", b"", 28 * len(entries)
    for name, guid, age in entries:
        record = b"RSDS" + guid + struct.pack("<I", age) + name.encode() + b"\0"
        rows += struct.pack("<IIHHIIII", 0, 0, 0, 0, 2, len(record), 0x1000 + at, 0x200 + at)
        body += record
        at += len(record)
    section = (rows + body).ljust(0x200, b"\0")
    directories = [(0, 0)] * 16
    if entries:
        directories[6] = (0x1000, len(rows))
    optional = struct.pack("<H", 0x20B).ljust(108, b"\0") + struct.pack("<I", 16) + b"".join(struct.pack("<II", *d) for d in directories)
    head = b"MZ".ljust(0x3C, b"\0") + struct.pack("<I", 0x40) + b"PE\0\0" + struct.pack("<HHIIIHH", 0x8664, 1, 0, 0, 0, len(optional), 0x22) + optional
    head += b".rdata\0\0" + struct.pack("<IIII", len(section), 0x1000, len(section), 0x200) + b"\0" * 16
    return head.ljust(0x200, b"\0") + section


def made_pdb(path, guid, age, info_age=1, names=b""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "engine" / "build" / "tests" / "pdb"))
    from make_fixtures import write_msf
    info = struct.pack("<III", 20000404, 0, info_age) + guid + b"\0" * 700
    debug = struct.pack("<iII", -1, 19990903, age) + b"\0" * 600
    path.parent.mkdir(parents=True, exist_ok=True)
    write_msf(path, [None, info, b"types" + names, debug], 3773, b"C:\\stale", 3)


def self_test():
    from test_temp import temp_dir
    findings = []
    ours, players, others = bytes(range(16)), bytes(range(16, 32)), bytes(range(32, 48))
    stamp = "windows-0.1.0-dev+0123456789ab.jageexport"

    def packed(feed, engine, symbols):
        """A feed of one engine; the packages `jage engine pack` writes, in small. symbols None: no symbols package."""
        feed.mkdir(parents=True)
        for name, prefix, files in ((f"engine-{stamp}", "engine/", engine), (f"engine-symbols-{stamp}", "symbols/", symbols)):
            if files is None:
                continue
            with zipfile.ZipFile(feed / name, "w", zipfile.ZIP_DEFLATED) as z:
                for file, data in files.items():
                    z.writestr(prefix + file, data)
        for other in ("engine-linux-0.1.0-dev+0123456789ab.jageexport", "engine-windows-x86_64-core-0.1.0-dev+0123456789ab.jageexport", "engine-part-windows-x86_64-aot-0123456789abcdef.jageexport"):
            (feed / other).write_bytes(b"not read")
        return check(feed)[0]

    def expect(what, got, *words):
        if bool(got) != bool(words) or any(not any(w in g for g in got) for w in words) or len(got) > max(1, len(words)):
            findings.append(f"{what}: {got}, expected {'one finding with ' + ' and one with '.join(words) if words else 'none'}")

    with temp_dir("engine-symbols") as work:
        work = Path(work)
        install, build, out = work / "install", work / "build", work / "out"
        programs = {"bin/jage.exe": ("jage.pdb", ours, 1), "player/runtime/jage-player.exe": ("jage-player.pdb", players, 1), "player/runtime/framework/jage-player.exe": ("jage-player.pdb", others, 2)}
        engine = {name: made_program([entry]) for name, entry in programs.items()}
        engine |= {"dotnet/dotnet.exe": b"another maker's", "bin/slang.dll": b"another maker's", "csharp/bin/Jage.Runtime.pdb": b"BSJB portable", "player/runtime/csharp/Jage.Runtime.pdb": b"BSJB portable",
                   "player/runtimes/other/dotnet/createdump.exe": b"another maker's"}
        # the .NET SDK for Windows ships this one
        made_pdb(work / "libnethost.pdb", others, 1)
        engine["dotnet/packs/Microsoft.NETCore.App.Host.win-x64/10.0.12/runtimes/win-x64/native/libnethost.pdb"] = (work / "libnethost.pdb").read_bytes()
        for name, data in engine.items():
            (install / name).parent.mkdir(parents=True, exist_ok=True)
            (install / name).write_bytes(data)
        made_pdb(build / "cli/jage.pdb", ours, 1)
        made_pdb(build / "player/runtime/symbols/jage-player.pdb", players, 1)
        # the age that counts is the debug stream's: the info stream of this one has another
        made_pdb(build / "player/runtime/framework/symbols/jage-player.pdb", others, 2, 1)

        expect("collect", collect(install, build, out)[0])
        expect("collect again", collect(install, build, out)[0])
        files = {p.relative_to(out).as_posix(): p.read_bytes() for p in out.rglob("*") if p.is_file()}
        if sorted(files) != ["bin/jage.pdb", "player/runtime/framework/jage-player.pdb", "player/runtime/jage-player.pdb"]:
            findings.append(f"collect wrote {sorted(files)}")
        expect("a whole pair", packed(work / "whole", engine, files))
        lines = check(work / "whole")[1]
        if len(lines) != 4 or f"symbols/bin/jage.pdb: {len(files['bin/jage.pdb']) / MB:.1f} MB" not in lines[0] or told(ours, 1) not in lines[0]:
            findings.append(f"the report of a whole pair is {lines}")

        # what the job packed before: the plain player's PDB alone
        expect("the player's PDB alone", packed(work / "player", engine, {"jage-player.pdb": files["player/runtime/jage-player.pdb"]}),
               "bin/jage.exe names jage.pdb, but", "player/runtime/jage-player.exe names", "player/runtime/framework/jage-player.exe names")
        expect("no symbols package", packed(work / "none", engine, None), "has no symbols package")
        made_pdb(work / "relinked.pdb", others, 1)
        relinked = (work / "relinked.pdb").read_bytes()
        expect("the PDB of another link", packed(work / "relinked", engine, files | {"bin/jage.pdb": relinked}), "bin/jage.pdb in engine-symbols-" + stamp + " is the PDB of another link: it has " + told(others, 1))
        made_pdb(work / "older.pdb", ours, 2)
        expect("the PDB of another age", packed(work / "older", engine, files | {"bin/jage.pdb": (work / "older.pdb").read_bytes()}), told(ours, 2) + ", the program names " + told(ours, 1))
        expect("a PDB cut short", packed(work / "cut", engine, files | {"bin/jage.pdb": files["bin/jage.pdb"][:-512]}), "is no PDB this check reads")
        expect("a file that is no PDB", packed(work / "text", engine, files | {"bin/jage.pdb": b"jage.pdb"}), "no MSF 7.00 file")
        expect("a PDB beside jage.exe", packed(work / "beside", engine | {"bin/jage.pdb": files["bin/jage.pdb"]}, files), "holds bin/jage.pdb, the debug file of a native program")
        expect("a PDB beside a player", packed(work / "player-beside", engine | {"player/runtime/symbols/jage-player.pdb": files["player/runtime/jage-player.pdb"]}, files), "holds player/runtime/symbols/jage-player.pdb, the debug")
        expect("a PDB named with its folder", packed(work / "folder", engine | {"bin/jage.exe": made_program([("W:\\build\\cli\\jage.pdb", ours, 1)])}, files), "names its PDB with a folder: W:\\build\\cli\\jage.pdb")
        expect("a program without a PDB", packed(work / "bare", engine | {"bin/jage.exe": made_program([])}, files), "bin/jage.exe names no PDB: it was linked without /DEBUG")
        expect("a program with two PDBs", packed(work / "two", engine | {"bin/jage.exe": made_program([("jage.pdb", ours, 1), ("other.pdb", others, 1)])}, files), "bin/jage.exe names 2 PDBs, not one: jage.pdb, other.pdb")
        expect("an engine without jage.exe", packed(work / "empty", {n: d for n, d in engine.items() if n != "bin/jage.exe"}, files), "holds no bin/jage.exe")
        (work / "nothing").mkdir()
        expect("a feed without an engine", check(work / "nothing")[0], "holds no full engine package")

        # a build tree whose jage.exe was linked again after the install, and one without the PDB
        (build / "cli/jage.pdb").write_bytes(relinked)
        expect("collect after another link", collect(install, build, work / "again")[0], "jage.pdb is not there", "is the PDB of another link")
        # a PDB that names the build's folder, the source tree or the dependencies, in either slash form and any case; one that names other folders passes
        (build / "CMakeCache.txt").write_text("CMAKE_HOME_DIRECTORY:INTERNAL=W:/tree\nJAGE_DEPS_DIR:PATH=W:/deps\n", encoding="utf-8")
        for what, named, words in (("the build's folder", str(build / "cli" / "x.obj"), ("names 1 paths of this machine",)), ("the source tree", "\"w:\\Tree\\engine\\a.cpp\" -c", ("w:/tree/engine/a.cpp",)),
                                   ("the dependencies", "W:/deps/slang/lib/slang.lib", ("w:/deps/slang/lib/slang.lib",)), ("a dependency in an object's name", "engine\\csg\\CMakeFiles\\m.dir\\W_\\deps\\m\\a.cpp.obj", ("w_/deps/m/a.cpp.obj",)), ("other folders", "C:\\jage\\engine\\a.cpp\0W:\\treetop\\b.cpp", ())):
            made_pdb(build / "cli/jage.pdb", ours, 1, names=b"\0" + named.encode() + b"\0")
            expect(f"collect of a PDB that names {what}", collect(install, build, work / "named")[0], *words)
        # the program an engine with a build tree installs lies in a folder of its own
        made_pdb(build / "cli/install-bin/jage.pdb", ours, 1)
        expect("collect of an engine with a build tree", collect(install, build, work / "tree")[0])
        if (work / "tree/bin/jage.pdb").read_bytes() != files["bin/jage.pdb"]:
            findings.append("collect took the PDB of another program than the installed one")
    return findings


def main(argv):
    mode = argv[1] if len(argv) > 1 else ""
    if {"collect": 5, "check": 3, "--self-test": 2}.get(mode) != len(argv):
        sys.stderr.write(__doc__)
        return 2
    if mode == "--self-test":
        findings, lines = self_test(), ["engine symbols passed: a package without a program's own PDB, or with one beside a program, is refused, and so is a PDB that names a folder of the build"]
    elif mode == "collect":
        findings, summary = collect(Path(argv[2]), Path(argv[3]), Path(argv[4]))
        lines = [f"engine symbols: {summary}"]
    else:
        findings, lines = check(Path(argv[2]))
    for f in findings:
        print(f"engine symbols: {f}", file=sys.stderr)
    if not findings or mode == "check":
        print("\n".join(lines))
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
