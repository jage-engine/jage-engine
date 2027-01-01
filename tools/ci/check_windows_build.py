#!/usr/bin/env python3
"""Checks of a built Windows game's folder and of the player runtime it is built from (manual 28, "Windows: what a build ships"), one per ctest entry.

check_windows_build.py symbols <build> <symbols>   no .pdb file in the build; the CodeView entry of every executable and
                                                    of game/JageGame.dll names a bare PDB file name that exists under
                                                    <symbols>/<build id>/ with the image's GUID and age
check_windows_build.py paths <build> <root>...     no .exe or .dll of the build names a root, this machine's user profile
                                                    or its temp folder (USERPROFILE, TEMP, TMP), in either slash form, any
                                                    ASCII case, as bytes or UTF-16LE
check_windows_build.py runtime <build>             no .exe or .dll of the build imports (or delay-loads) a Visual C++
                                                    runtime library (MSVCP*, VCRUNTIME*, CONCRT*, VCCORLIB*, UCRTBASED) or a
                                                    Media Foundation library, which some editions of Windows lack.
                                                    libxess.dll may, as the engine opens it at first use and goes on
                                                    without it; no image may import libxess.dll itself
check_windows_build.py player <runtime> <exe> <root>...
                                                    the player runtime folder as the engine built it, with no manifest:
                                                    no .pdb outside symbols/ and framework/symbols/; its executable and the
                                                    framework player in framework/ each name a bare PDB file that lies in
                                                    the symbols/ beside them with the image's GUID and age, and its images and <exe>
                                                    (jage.exe) name no folder of this machine and import no Visual C++
                                                    runtime or Media Foundation library, as paths and runtime check them; D3D12/D3D12Core.dll
                                                    lies beside the player and beside <exe>, both executables export
                                                    D3D12SDKVersion equal to the DLL's own and D3D12SDKPath .\\D3D12\\;
                                                    the debug layer (d3d12SDKLayers.dll) lies beside the DLL of <exe> alone, in
                                                    the DLL's version, and nowhere in the runtime folder
check_windows_build.py layer <folder>...           no folder holds the debug layer or a link to it: an installed engine, a game.
                                                    A folder that is missing, empty or not readable is a finding: nothing is known of it
check_windows_build.py --self-test                 that check on folders of its own
check_windows_build.py d3d12 <build> <windows 10 build> <jage>
                                                    <build> holds no D3D12 folder, its manifest and its notices name none,
                                                    the game's program exports neither D3D12SDKVersion nor D3D12SDKPath, and
                                                    `jage verify` passes it. In <windows 10 build>, made with
                                                    --windows-10 on, the manifest lists D3D12/D3D12Core.dll with the file's
                                                    size and hash, and `jage verify` passes a copy of the build, fails one
                                                    whose DLL differs in a byte and one without the DLL, naming
                                                    D3D12/D3D12Core.dll each time. Neither holds d3d12SDKLayers.dll, and
                                                    `jage build info` reads the engine from the program's version
                                                    resource in both, where Windows itself reads the game's name and version
Prints one line per finding and exits 1 when there is one, else one summary line and 0.
"""

import hashlib
import json
import os
import re
import struct
import subprocess
import sys
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

MSF_MAGIC = b"Microsoft C/C++ MSF 7.00\r\n\x1aDS\x00\x00\x00"
CORE = "D3D12/D3D12Core.dll"
LAYER = "D3D12/d3d12SDKLayers.dll"
NO_LAYER = "no Direct3D 12 debug layer and no link to one"
SDK_PATH = ".\\D3D12\\"
SDK_EXPORTS = ("D3D12SDKVersion", "D3D12SDKPath")
NOTICE = "DirectX 12 Agility SDK runtime (D3D12Core.dll)"
VC_RUNTIME = re.compile(r"^(msvcp|vcruntime|concrt|vccorlib)\d.*\.dll$|^ucrtbased\.dll$", re.IGNORECASE)

# an optional part of Windows: a load-time import of one keeps the process from starting where it is missing
OPTIONAL_PART = re.compile(r"^(mf|mfplat|mfreadwrite|mfplay|mfcore|evr)\.dll$", re.IGNORECASE)

# opened at first use, never at the start of a process: where one does not load, the engine names the reason and takes another way
OPENED_LATE = ("libxess.dll",)


class Image:
    """The parts of a PE image the checks read: its sections, data directories and CodeView entry."""

    def __init__(self, path, data=None):
        self.path = path
        self.data = path.read_bytes() if data is None else data
        d = self.data
        if d[:2] != b"MZ":
            raise ValueError("no MZ header")
        pe = struct.unpack_from("<I", d, 0x3C)[0]
        if d[pe:pe + 4] != b"PE\x00\x00":
            raise ValueError("no PE signature")
        sections, opt_size = struct.unpack_from("<H", d, pe + 6)[0], struct.unpack_from("<H", d, pe + 20)[0]
        opt = pe + 24
        magic = struct.unpack_from("<H", d, opt)[0]
        self.pe64 = magic == 0x20B
        self.image_base = struct.unpack_from("<Q", d, opt + 24)[0] if self.pe64 else struct.unpack_from("<I", d, opt + 28)[0]
        dirs = opt + (112 if magic == 0x20B else 96)
        count = struct.unpack_from("<I", d, dirs - 4)[0]
        self.dirs = [struct.unpack_from("<II", d, dirs + 8 * i) for i in range(min(count, 16))]
        self.sections = []
        for i in range(sections):
            s = opt + opt_size + 40 * i
            vsize, va, rsize, raw = struct.unpack_from("<IIII", d, s + 8)
            self.sections.append((va, max(vsize, rsize), raw, rsize))

    def offset(self, rva):
        for va, size, raw, rsize in self.sections:
            if va <= rva < va + size and rva - va < rsize:
                return raw + rva - va
        raise ValueError(f"RVA {rva:#x} lies in no section")

    def cstring(self, rva):
        o = self.offset(rva)
        return self.data[o:self.data.index(b"\x00", o)].decode("ascii", "replace")

    def imports(self):
        names = []
        for index, size, name_at in ((1, 20, 12), (13, 32, 4)):
            if index >= len(self.dirs) or self.dirs[index][0] == 0:
                continue
            o = self.offset(self.dirs[index][0])
            while True:
                entry = self.data[o:o + size]
                if len(entry) < size or entry == b"\x00" * size:
                    break
                names.append(self.cstring(struct.unpack_from("<I", entry, name_at)[0]))
                o += size
        return names

    def exports(self):
        """{name: RVA} of the export directory."""
        if not self.dirs or self.dirs[0][0] == 0:
            return {}
        o = self.offset(self.dirs[0][0])
        _, names, functions, name_table, ordinals = struct.unpack_from("<IIIII", self.data, o + 20)
        out = {}
        for i in range(names):
            name = self.cstring(struct.unpack_from("<I", self.data, self.offset(name_table) + 4 * i)[0])
            ordinal = struct.unpack_from("<H", self.data, self.offset(ordinals) + 2 * i)[0]
            out[name] = struct.unpack_from("<I", self.data, self.offset(functions) + 4 * ordinal)[0]
        return out

    def exported_u32(self, name):
        rva = self.exports().get(name)
        return None if rva is None else struct.unpack_from("<I", self.data, self.offset(rva))[0]

    def exported_text(self, name):
        """The string an exported pointer variable points to, read through its preferred address."""
        rva = self.exports().get(name)
        if rva is None:
            return None
        va = struct.unpack_from("<Q" if self.pe64 else "<I", self.data, self.offset(rva))[0]
        return self.cstring(va - self.image_base)

    def codeview(self):
        """(PDB name, GUID bytes, age) of every RSDS entry of the debug directory."""
        out = []
        if len(self.dirs) <= 6 or self.dirs[6][0] == 0:
            return out
        o, end = self.offset(self.dirs[6][0]), self.offset(self.dirs[6][0]) + self.dirs[6][1]
        while o + 28 <= end:
            kind, size, _, raw = struct.unpack_from("<IIII", self.data, o + 12)
            if kind == 2 and self.data[raw:raw + 4] == b"RSDS":
                name_end = self.data.index(b"\x00", raw + 24)
                out.append((self.data[raw + 24:name_end].decode("utf-8", "replace"), self.data[raw + 4:raw + 20], struct.unpack_from("<I", self.data, raw + 20)[0]))
            o += 28
        return out


def pdb_identity(source):
    """(GUID bytes, age) of an MSF 7.00 file, a path or an open file: the GUID of its info stream (1) and the age of its debug stream (3), which debuggers and `jage crash show` compare with the image's."""
    if isinstance(source, Path):
        with source.open("rb") as opened:
            return pdb_identity(opened)
    size = source.seek(0, os.SEEK_END)

    def read(at, count):
        source.seek(at)
        out = source.read(count)
        if len(out) != count:
            raise ValueError("the file ends inside one of its streams")
        return out

    head = read(0, 56) if size >= 56 else b""
    if not head.startswith(MSF_MAGIC):
        raise ValueError("no MSF 7.00 file")
    bs, _, blocks, dir_bytes, _, map_block = struct.unpack_from("<IIIIII", head, 32)
    if bs == 0 or blocks * bs != size or dir_bytes > size:
        raise ValueError("the file is not its block count times its block size")
    dir_blocks = -(-dir_bytes // bs)
    directory = b"".join(read(b * bs, bs) for b in struct.unpack(f"<{dir_blocks}I", read(map_block * bs, 4 * dir_blocks)))[:dir_bytes]
    streams = struct.unpack_from("<I", directory, 0)[0]
    if streams < 4 or dir_bytes < 4 + 4 * streams:
        raise ValueError("no PDB info and debug stream")
    starts, at = [], 4 + 4 * streams
    for stream_bytes in struct.unpack_from("<4I", directory, 4):
        used = 0 if stream_bytes == 0xFFFFFFFF else -(-stream_bytes // bs)
        starts.append(struct.unpack_from("<I", directory, at)[0] * bs if used else None)
        at += 4 * used
    if starts[1] is None or starts[3] is None:
        raise ValueError("no PDB info and debug stream")
    return read(starts[1] + 12, 16), struct.unpack("<I", read(starts[3] + 8, 4))[0]


def images(build):
    return sorted(p for p in build.rglob("*") if p.is_file() and p.suffix.lower() in (".exe", ".dll"))


def check_symbols(build, symbols):
    findings = []
    pdbs = sorted(p.relative_to(build).as_posix() for p in build.rglob("*") if p.is_file() and p.suffix.lower() == ".pdb")
    findings += [f"the build ships the symbol file {p}" for p in pdbs]
    build_id = json.loads((build / "manifest.json").read_text(encoding="utf-8"))["identity"]["build"]
    named = 0
    owned = [p for p in images(build) if p.suffix.lower() == ".exe" or p.relative_to(build).as_posix() == "game/JageGame.dll"]
    for image in owned:
        rel = image.relative_to(build).as_posix()
        entries = Image(image).codeview()
        if not entries:
            findings.append(f"{rel} names no PDB")
        for name, guid, age in entries:
            named += 1
            if "/" in name or "\\" in name or ":" in name:
                findings.append(f"{rel} names its PDB with a folder: {name}")
                continue
            stored = symbols / build_id / name
            if not stored.is_file():
                findings.append(f"{rel} names {name}, which is not under the build id at {stored}")
                continue
            if pdb_identity(stored) != (guid, age):
                findings.append(f"{rel} names {name}, but {stored} is the PDB of another link (GUID or age differ)")
    if not any(p.suffix.lower() == ".exe" for p in owned):
        findings.append("the build holds no executable")
    return findings, f"no PDB in the build; {named} PDBs of {', '.join(p.relative_to(build).as_posix() for p in owned)} stored under {build_id} with their GUID and age"


def machine_roots(roots):
    """The roots named and this machine's user profile and temp folders, each that is set and longer than a drive's root."""
    out = list(roots)
    for name in ("USERPROFILE", "TEMP", "TMP"):
        value = os.environ.get(name, "").rstrip("/\\")
        if len(value) > 3 and value not in out:
            out.append(value)
    return out


def check_paths(base, checked, roots):
    findings = []
    forms = set()
    for root in machine_roots(roots):
        r = root.rstrip("/\\")
        for form in (r.replace("\\", "/"), r.replace("/", "\\")):
            forms.add(form.lower())
    needles = [(f, f.encode("utf-8")) for f in sorted(forms)] + [(f + " (UTF-16LE)", f.encode("utf-16-le")) for f in sorted(forms)]
    for image in checked:
        text = image.read_bytes().lower()
        for what, needle in needles:
            at = text.find(needle)
            if at >= 0:
                findings.append(f"{shown(base, image)} names {what} at byte {at}")
    return findings, f"{len(checked)} images name none of {len(forms)} root forms"


def check_runtime(base, checked):
    findings = []
    late = [image for image in checked if image.name.lower() in OPENED_LATE]
    for image in checked:
        for dll in Image(image).imports():
            if dll.lower() in OPENED_LATE or image not in late and (VC_RUNTIME.match(dll) or OPTIONAL_PART.match(dll)):
                findings.append(f"{shown(base, image)} imports {dll}")
    return findings, f"{len(checked) - len(late)} images import no Visual C++ runtime, no Media Foundation library and none of {', '.join(OPENED_LATE)}"


def shown(base, path):
    return path.relative_to(base).as_posix() if path.is_relative_to(base) else path.as_posix()


def everything_below(folder, strict):
    """Each file and folder below the folder, also behind a link to a folder, as the packer takes them. Strict: one that cannot be read raises."""
    def refuse(error):
        if strict:
            raise error
    seen = set()
    for base, folders, files in os.walk(folder, onerror=refuse, followlinks=True):
        real = os.path.realpath(base)
        if real in seen:
            folders.clear()
            continue
        seen.add(real)
        yield from (Path(base) / name for name in folders + files)


def layers_below(folder, kept=None):
    """One line per debug layer and per link to one below the folder, the file `kept` left out: neither ever ships."""
    name, findings = LAYER.rsplit("/", 1)[-1].lower(), []
    # beside the kept layer of the build tree, tests make and remove folders while this reads
    for path in sorted(everything_below(folder, strict=kept is None)):
        if path == kept:
            continue
        if path.name.lower() == name:
            findings.append(f"{path.as_posix()}: the debug layer never ships")
        elif path.is_symlink() and re.split(r"[\\/]", os.readlink(path))[-1].lower() == name:
            findings.append(f"{path.as_posix()} links to a debug layer, which never ships")
    return findings


def check_shipped(folder):
    """What keeps a folder from going out: a debug layer, and a folder nobody could look into."""
    if not folder.is_dir():
        return [f"{folder} is no folder"]
    try:
        return layers_below(folder) or ([] if any(folder.iterdir()) else [f"{folder} is empty"])
    except OSError as error:
        return [f"{error.filename} cannot be read: {error.strerror}"]


def file_version(path):
    """The four numbers of the version resource, None without one."""
    data = path.read_bytes()
    at = data.rfind(b"\xbd\x04\xef\xfe")
    if at < 0 or at + 16 > len(data):
        return None
    high, low = struct.unpack_from("<II", data, at + 8)
    return f"{high >> 16}.{high & 0xFFFF}.{low >> 16}.{low & 0xFFFF}"


def check_layer_beside(folder):
    """The build tree's jage validates with the layer of its own runtime: the one file, in the runtime's version."""
    core, layer = folder / CORE, folder / LAYER
    findings = layers_below(folder, layer)
    if not layer.is_file():
        findings.append(f"{layer.as_posix()} is missing: a validating device of this jage finds no debug layer")
    elif core.is_file() and file_version(layer) != file_version(core):
        findings.append(f"{layer.as_posix()} is version {file_version(layer)}, and {CORE} beside it {file_version(core)}")
    return findings


def small_program(names):
    """A Windows program of one section whose export table has these names."""
    head = bytearray(0x200)
    head[:2] = b"MZ"
    struct.pack_into("<I", head, 0x3C, 0x80)
    struct.pack_into("<4sHHIIIHH", head, 0x80, b"PE\0\0", 0x8664, 1, 0, 0, 0, 240, 0x22)
    struct.pack_into("<H", head, 0x98, 0x20B)
    struct.pack_into("<III", head, 0x98 + 108, 16, 0x1000, 0x200)
    struct.pack_into("<8sIIII", head, 0x98 + 240, b".rdata", 0x1000, 0x1000, 0x400, 0x200)
    body = bytearray(0x400)
    struct.pack_into("<IIIIII", body, 16, 1, len(names), len(names), 0x1040, 0x1080, 0x10C0)
    at = 0x100
    for i, name in enumerate(names):
        struct.pack_into("<I", body, 0x40 + 4 * i, 0x1300 + 8 * i)
        struct.pack_into("<I", body, 0x80 + 4 * i, 0x1000 + at)
        struct.pack_into("<H", body, 0xC0 + 2 * i, i)
        body[at:at + len(name) + 1] = name.encode() + b"\0"
        at += len(name) + 1
    return bytes(head + body)


def self_test():
    wrong = []
    with temp_dir("windows-layer") as tmp:
        clean, planted, linked, tree, away = (Path(tmp) / n for n in ("clean", "planted", "linked", "tree", "away"))
        for folder in (clean, planted, linked, tree):
            (folder / "bin" / "D3D12").mkdir(parents=True)
            (folder / "bin" / CORE).write_bytes(b"\xbd\x04\xef\xfe" + struct.pack("<III", 0x10000, 1 << 16 | 621, 0))
        (planted / "bin" / "D3D12" / "D3D12SDKLAYERS.DLL").write_bytes(b"x")
        cases = [("a clean folder", layers_below(clean), 0), ("a layer in other letters", layers_below(planted), 1), ("no layer beside the build tree's jage", check_layer_beside(tree / "bin"), 1)]
        try:
            os.symlink(Path("..") / "x64" / "d3d12SDKLayers.dll", linked / "bin" / "debug.dll")
            cases.append(("a link under another name", layers_below(linked), 1))
            away.mkdir()
            os.symlink(planted / "bin", away / "more", target_is_directory=True)
            os.symlink(away, away / "round", target_is_directory=True)
            cases.append(("a layer behind a link to a folder", layers_below(away), 1))
        except OSError as refused:
            print(f"this system makes no link here ({refused}): the cases of links are left out")
        layer = tree / "bin" / LAYER
        layer.write_bytes((tree / "bin" / CORE).read_bytes())
        cases += [("the layer of the runtime", check_layer_beside(tree / "bin"), 0), ("that layer where nothing may lie", layers_below(tree), 1)]
        layer.write_bytes(b"\xbd\x04\xef\xfe" + struct.pack("<III", 0x10000, 1 << 16 | 618, 0))
        cases.append(("the layer of another version", check_layer_beside(tree / "bin"), 1))
        scan = os.scandir

        def shut(path):
            if Path(path) == clean / "bin":
                raise PermissionError(13, "Permission denied", str(path))
            return scan(path)
        with mock.patch.object(os, "scandir", shut):
            cases.append(("a folder that cannot be read", check_shipped(clean), 1))
        game = Path(tmp) / "game"
        game.mkdir()
        (game / "Tide.exe").write_bytes(small_program(["NvOptimusEnablement"]))
        (game / "manifest.json").write_text('{"identity": {"product": "Tide"}, "files": [{"path": "Tide.exe"}]}', encoding="utf-8")
        (game / "THIRD_PARTY_NOTICES.txt").write_text("Third-party software in JAGE and in the games built with it\n", encoding="utf-8")
        cases.append(("a game without the runtime", check_no_d3d12(game), 0))
        (game / "Tide.exe").write_bytes(small_program(["D3D12SDKPath", "D3D12SDKVersion", "NvOptimusEnablement"]))
        cases.append(("its player with both names", check_no_d3d12(game), 2))
        (game / CORE).parent.mkdir()
        (game / CORE).write_bytes(b"x")
        (game / "manifest.json").write_text(json.dumps({"identity": {"product": "Tide"}, "files": [{"path": CORE}]}), encoding="utf-8")
        (game / "THIRD_PARTY_NOTICES.txt").write_text(NOTICE, encoding="utf-8")
        cases.append(("the whole runtime where none belongs", check_no_d3d12(game), 6))
        wrong = [f"{what}: {len(found)} findings, expected {count}: {found}" for what, found, count in cases if len(found) != count]
        # the command line, as the scripts that make a package call it
        (Path(tmp) / "empty").mkdir()
        for what, folders, code, said in (("a clean folder", [clean], 0, NO_LAYER), ("a layer beside a clean folder", [clean, planted], 1, "D3D12SDKLAYERS.DLL: the debug layer never ships"),
                                          ("a missing folder", [Path(tmp) / "gone"], 1, "gone is no folder"), ("an empty folder", [Path(tmp) / "empty"], 1, "empty is empty"), ("no folder", [], 2, "")):
            ran = subprocess.run([sys.executable, "-X", "utf8", "-I", __file__, "layer", *map(str, folders)], capture_output=True, text=True, encoding="utf-8", timeout=120, check=False)
            cases.append(what)
            if ran.returncode != code or said not in ran.stdout or (code != 0) == (NO_LAYER in ran.stdout):
                wrong.append(f"the command line over {what} ends with {ran.returncode}, expected {code}, and says {ran.stdout.strip()!r}")
    for line in wrong:
        print(f"self-test failed: {line}")
    if not wrong:
        print(f"the debug layer is found by name and by link, and accepted beside the build tree's own runtime alone; a game's Direct3D 12 runtime is found by file, manifest, notice and export ({len(cases)} cases)")
    return 1 if wrong else 0


def check_d3d12_beside(base, exes, tree_exes=()):
    """The Direct3D 12 runtime in D3D12/ beside each executable, whose two exports name it (manual 08, "The Direct3D 12 runtime")."""
    findings = []
    for folder in {exe.parent for exe in exes}:
        findings += layers_below(folder)
    for folder in {exe.parent for exe in tree_exes}:
        findings += check_layer_beside(folder)
    for exe in [*exes, *tree_exes]:
        folder = exe.parent
        core = folder / CORE
        if not core.is_file():
            findings.append(f"{shown(base, core)} is missing beside {exe.name}")
            continue
        if not exe.is_file():
            findings.append(f"{shown(base, exe)} is missing")
            continue
        wanted, image = Image(core).exported_u32("D3D12SDKVersion"), Image(exe)
        version, path = image.exported_u32("D3D12SDKVersion"), image.exported_text("D3D12SDKPath")
        if wanted is None:
            findings.append(f"{shown(base, core)} exports no D3D12SDKVersion")
        elif version != wanted:
            findings.append(f"{shown(base, exe)} exports D3D12SDKVersion {version}, and {CORE} beside it is {wanted}")
        if path != SDK_PATH:
            findings.append(f"{shown(base, exe)} exports D3D12SDKPath {path!r}, not {SDK_PATH!r}")
    return findings


def manifest_files(build):
    return {f["path"]: f for f in json.loads((build / "manifest.json").read_text(encoding="utf-8"))["files"]}


def identity_of(build):
    return json.loads((build / "manifest.json").read_text(encoding="utf-8"))["identity"]


def program_of(build):
    return build / (identity_of(build)["product"] + ".exe")


def notices_of(build):
    notices = build / "THIRD_PARTY_NOTICES.txt"
    return notices.read_text(encoding="utf-8") if notices.is_file() else ""


def verify(jage, build):
    run = subprocess.run([str(jage), "verify", str(build)], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=900, check=False)
    return run.returncode, (run.stdout + run.stderr).strip()


def check_no_d3d12(build):
    """A game without the setting: no file of the runtime, no name of it in the manifest, the notices and the player's exports."""
    findings = [f"{shown(build, p)}: a game for Windows 11 carries no Direct3D 12 runtime" for p in sorted(build.rglob("*")) if "d3d12" in p.name.lower()]
    findings += [f"manifest.json lists {path}" for path in manifest_files(build) if "d3d12" in path.lower()]
    notices = notices_of(build)
    if "Third-party software in JAGE" not in notices or "D3D12Core.dll" in notices:
        findings.append("THIRD_PARTY_NOTICES.txt is missing or names D3D12Core.dll, which the build does not carry")
    player = program_of(build)
    exported = Image(player).exports() if player.is_file() else dict.fromkeys(SDK_EXPORTS)
    return findings + [f"{player.name} is missing or exports {name}, so Windows looks for a runtime beside it" for name in SDK_EXPORTS if name in exported]


def check_marks(build, jage):
    """The engine, the game's name and its version in the program's version resource, and no software of another platform in the notices."""
    findings = []
    if any(other in notices_of(build) for other in ("for Android (", "for iOS (", "ARCore SDK")):
        findings.append("THIRD_PARTY_NOTICES.txt names software of another platform")
    info = subprocess.run([str(jage), "build", "info", str(build), "--json"], capture_output=True, text=True, encoding="utf-8", timeout=300, check=False)
    marks = json.loads(info.stdout)["marks"] if info.returncode == 0 else []
    if not any(m["file"].endswith(program_of(build).name) and m["engine"] == "JAGE Engine" for m in marks):
        findings.append(f"{program_of(build).name} names no engine in its version resource: {info.stdout or info.stderr}")
    if os.name == "nt":
        product, version = (identity_of(build)[key] for key in ("product", "version"))
        said = subprocess.run(["powershell", "-NoProfile", "-Command", "[Console]::OutputEncoding=[Text.Encoding]::UTF8;$v=(Get-Item -LiteralPath $env:JAGE_PROGRAM).VersionInfo;$v.FileDescription;$v.ProductName;$v.ProductVersion"],
                              env=dict(os.environ, JAGE_PROGRAM=str(program_of(build))), capture_output=True, text=True, encoding="utf-8", timeout=300, check=False)
        if said.stdout.split("\n")[:3] != [product, product, version]:
            findings.append(f"Windows reads the names and the version {said.stdout.splitlines()} from {program_of(build).name}, not {product!r} twice and {version!r}: {said.stderr.strip()}")
    return findings


def check_d3d12_builds(plain, build, jage):
    """Both answers to "Also run on Windows 10"; `jage verify` passes each, and fails a changed or a missing DLL by name."""
    findings = check_no_d3d12(plain) + check_marks(plain, jage)
    code, said = verify(jage, plain)
    if code != 0:
        findings.append(f"jage verify fails {plain} (exit {code}): {said[-600:]}")
    core, entry = build / CORE, manifest_files(build).get(CORE)
    findings += check_d3d12_beside(build, [program_of(build)]) + check_marks(build, jage)
    if NOTICE not in notices_of(build):
        findings.append(f"THIRD_PARTY_NOTICES.txt lacks the notice for {CORE}")
    if entry is None:
        findings.append(f"manifest.json lists no {CORE}")
    elif core.is_file():
        data = core.read_bytes()
        if entry.get("size") != len(data) or entry.get("hash") != hashlib.sha256(data).hexdigest():
            findings.append(f"manifest.json lists {CORE} with size {entry.get('size')} and hash {entry.get('hash')}, the file has {len(data)} and {hashlib.sha256(data).hexdigest()}")
    if findings:
        return findings, ""
    with temp_dir("windows-d3d12") as tmp:
        copy = Path(tmp) / "build"
        copy_project(build, copy, layout=True)
        target = copy / CORE
        original = target.read_bytes()
        changed = bytearray(original)
        changed[len(changed) // 2] ^= 0xFF
        for case, prepare in (("intact", lambda: None), ("changed", lambda: target.write_bytes(bytes(changed))), ("missing", target.unlink)):
            prepare()
            code, said = verify(jage, copy)
            if case == "intact" and code != 0:
                findings.append(f"jage verify fails the intact copy (exit {code}): {said[-600:]}")
            elif case != "intact" and (code == 0 or CORE not in said.replace("\\", "/")):
                findings.append(f"jage verify of the copy with the {case} {CORE} exits {code} and says: {said[-600:]}")
    return findings, f"without the setting no file, manifest line, notice or export names a Direct3D 12 runtime and jage verify passes; with it manifest.json lists {CORE} with its size and hash; jage verify passes the intact copy and fails the changed and the missing DLL by name"


def check_player(runtime, exes, roots):
    """The runtime folder the engine builds (player/runtime) and the CLI beside it, before any build ships them."""
    findings = []
    server = runtime / "server"  # built only for modules that need it; CMake makes its empty symbols/ in every build
    layouts = [runtime, runtime / "framework"] + ([server] if server.is_dir() and any(p.name != "symbols" for p in server.iterdir()) else [])
    kept = [layout / "symbols" for layout in layouts]
    shipped = [p for p in runtime.rglob("*") if p.is_file() and not any(p.is_relative_to(k) for k in kept)]
    findings += [f"{shown(runtime, p)} lies beside the player: its symbols belong in symbols/" for p in shipped if p.suffix.lower() == ".pdb"]
    checked = sorted(p for p in shipped if p.suffix.lower() in (".exe", ".dll")) + [Path(e) for e in exes]
    players = [p for p in checked if p.parent in layouts and p.suffix.lower() == ".exe"]
    findings += [f"{layout} holds no executable" for layout in layouts if not any(p.parent == layout for p in players)]
    for image in players + [Path(e) for e in exes]:
        entries = Image(image).codeview()
        if not entries:
            findings.append(f"{shown(runtime, image)} names no PDB")
        for name, guid, age in entries:
            if "/" in name or "\\" in name or ":" in name:
                findings.append(f"{shown(runtime, image)} names its PDB with a folder: {name}")
            elif image in players:
                stored = image.parent / "symbols" / name
                if not stored.is_file():
                    findings.append(f"{shown(runtime, image)} names {name}, which is not in {stored.parent}")
                elif pdb_identity(stored) != (guid, age):
                    findings.append(f"{shown(runtime, image)} names {name}, but {shown(runtime, stored)} is the PDB of another link (GUID or age differ)")
    paths, paths_summary = check_paths(runtime, checked, roots)
    imports, imports_summary = check_runtime(runtime, checked)
    findings += check_d3d12_beside(runtime, players, [Path(e) for e in exes])
    return findings + paths + imports, f"{CORE} with matching exports beside each executable; no PDB beside {', '.join(shown(runtime, p) for p in players)}, each named bare and in the symbols/ beside it with its GUID and age; {paths_summary}; {imports_summary}"


def main(argv):
    if argv[1:] == ["--self-test"]:
        return self_test()
    if len(argv) > 2 and argv[1] == "layer":
        findings = [line for f in argv[2:] for line in check_shipped(Path(f))]
        print("\n".join(findings) or NO_LAYER)
        return 1 if findings else 0
    if len(argv) < 3 or argv[1] not in ("symbols", "paths", "runtime", "player", "d3d12") or (argv[1] == "symbols" and len(argv) != 4) or (argv[1] == "d3d12" and len(argv) != 5) or (argv[1] == "runtime" and len(argv) != 3) or (argv[1] == "player" and len(argv) < 4):
        sys.stderr.write(__doc__)
        return 2
    build = Path(argv[2])
    if argv[1] == "player":
        if not build.is_dir() or not Path(argv[3]).is_file():
            print(f"{build} is no folder or {argv[3]} no file: the build of jage_player_runtime and jage makes them")
            return 1
        findings, summary = check_player(build, [argv[3]], argv[4:])
        for f in findings:
            print(f)
        if not findings:
            print(summary)
        return 1 if findings else 0
    for made in (build, Path(argv[3])) if argv[1] == "d3d12" else (build,):
        if not (made / "manifest.json").is_file():
            print(f"{made} holds no manifest.json: build.player writes it")
            return 1
    if argv[1] == "symbols":
        findings, summary = check_symbols(build, Path(argv[3]))
    elif argv[1] == "d3d12":
        findings, summary = check_d3d12_builds(build, Path(argv[3]), argv[4])
    elif argv[1] == "paths":
        findings, summary = check_paths(build, images(build), argv[3:])
    else:
        findings, summary = check_runtime(build, images(build))
    for f in findings:
        print(f)
    if not findings:
        print(summary)
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
