#!/usr/bin/env python3
"""Every ELF image of an Android build matches its ABI's page alignment (manual 01, "Android"; the 16 KB rules for arm64-v8a are those of
https://developer.android.com/guide/practices/page-sizes, sections "Check the alignment of ELF segments for shared libraries" and
"Verify 16 KB compliance for RELRO"; armeabi-v7a uses 4 KB pages).
Walks a build directory (the CMakeFiles folders of CMake's own probes left out) and reads the program headers of every ELF shared object and
executable in it for the selected ABI (--abi arm64-v8a or armeabi-v7a, default arm64-v8a); relocatable objects, archives and other files are
skipped. One line per finding, exit 1:
  - a LOAD segment aligned to less than the ABI's page size (16384 for arm64-v8a, 4096 for armeabi-v7a);
  - a LOAD segment whose file offset and address differ modulo its alignment, which no loader maps;
  - a GNU_RELRO segment whose end is not page aligned while writable data follows it in its LOAD segment: the loader's read-only page
    then covers that data and the first write to it crashes;
  - an ELF image whose class, endianness or machine does not match the ABI, or whose program header table lies outside the file;
  - no shared object at all below the directory, so a build that produced nothing never passes.
Usage: check_elf_alignment.py [--abi arm64-v8a|armeabi-v7a] <build directory>; --self-test proves each finding on files of its own."""
import argparse
import os
import pathlib
import struct
import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402

PT_LOAD, PT_INTERP, PT_GNU_RELRO = 1, 3, 0x6474E552
ET_EXEC, ET_DYN = 2, 3
EM_ARM, EM_AARCH64 = 40, 183
HEADER64 = struct.Struct("<16sHHIQQQIHHHHHH")
PHDR64 = struct.Struct("<IIQQQQQQ")
HEADER32 = struct.Struct("<16sHHIIIIIHHHHHH")
PHDR32 = struct.Struct("<IIIIIIII")

ABIS = {
    "arm64-v8a": {"class": 2, "bits": 64, "machine": EM_AARCH64, "page": 16384, "header": HEADER64, "phdr": PHDR64},
    "armeabi-v7a": {"class": 1, "bits": 32, "machine": EM_ARM, "page": 4096, "header": HEADER32, "phdr": PHDR32},
}


def check_file(path, data, abi="arm64-v8a"):
    """(kind, findings) of one file: kind is None for a file that is no ELF image, else 'shared object' or 'executable'"""
    if data[:4] != b"\x7fELF":
        return None, []
    spec = ABIS[abi]
    header, phdr, page = spec["header"], spec["phdr"], spec["page"]
    if len(data) < header.size or data[4] != spec["class"] or data[5] != 1:
        return "image", [f"{path}: not a {spec['bits']}-bit little-endian ELF image ({abi})"]
    if spec["bits"] == 64:
        _, e_type, e_machine, _, _, phoff, _, _, _, phentsize, phnum, _, _, _ = header.unpack_from(data)
    else:
        _, e_type, e_machine, _, _, phoff, _, _, _, phentsize, phnum, _, _, _ = header.unpack_from(data)
    if e_type not in (ET_EXEC, ET_DYN):
        return None, []
    if e_machine != spec["machine"]:
        return "image", [f"{path}: ELF machine {e_machine} does not match {abi} ({spec['machine']})"]
    if phentsize != phdr.size or phoff > len(data) or phnum * phdr.size > len(data) - phoff:
        return "image", [f"{path}: the program header table ({phnum} entries at {phoff}) lies outside the file of {len(data)} bytes"]
    if spec["bits"] == 64:
        # (p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align)
        headers = [phdr.unpack_from(data, phoff + i * phdr.size) for i in range(phnum)]
    else:
        # Elf32_Phdr order: (p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align)
        headers = [(t, fl, off, va, pa, fsz, msz, al) for t, off, va, pa, fsz, msz, fl, al in (phdr.unpack_from(data, phoff + i * phdr.size) for i in range(phnum))]
    kind = "executable" if e_type == ET_EXEC or any(h[0] == PT_INTERP for h in headers) else "shared object"
    findings = []
    loads = [h for h in headers if h[0] == PT_LOAD]
    for n, (_, flags, offset, vaddr, _, _, memsz, align) in enumerate(loads):
        if align < page:
            findings.append(f"{path}: LOAD segment {n} at 0x{vaddr:x} is aligned to {align} bytes, under {page}")
        elif (align & (align - 1)) != 0:
            findings.append(f"{path}: LOAD segment {n} at 0x{vaddr:x} is aligned to {align} bytes, which is no power of two")
        elif offset % align != vaddr % align:
            findings.append(f"{path}: LOAD segment {n} has offset 0x{offset:x} and address 0x{vaddr:x}, which differ modulo its alignment {align}")
    for (_, _, _, vaddr, _, _, memsz, _) in (h for h in headers if h[0] == PT_GNU_RELRO):
        end = vaddr + memsz
        if end % page == 0:
            continue
        owner = [h for h in loads if h[3] <= vaddr < h[3] + h[6]]
        if owner and owner[0][3] + owner[0][6] == end:
            continue
        findings.append(f"{path}: GNU_RELRO ends at 0x{end:x}, not {page // 1024} KB aligned, and writable data follows it in the same LOAD segment")
    return kind, findings


def check_tree(root, abi="arm64-v8a"):
    """(counts by kind, findings) of every ELF image below root"""
    counts, findings = {"shared object": 0, "executable": 0}, []
    root_path = pathlib.Path(root)
    for folder, dirs, files in os.walk(root):
        at_root = pathlib.Path(folder) == root_path
        dirs[:] = sorted(d for d in dirs if d != "CMakeFiles" and not (at_root and d == "android-apk"))
        for name in sorted(files):
            path = pathlib.Path(folder) / name
            if path.is_symlink() or not path.is_file():
                continue
            with open(path, "rb") as f:
                if f.read(4) != b"\x7fELF":
                    continue
            kind, found = check_file(path.relative_to(root), path.read_bytes(), abi=abi)
            if kind in counts:
                counts[kind] += 1
            findings += found
    if counts["shared object"] == 0:
        findings.append(f"{root}: no ELF shared object below the directory")
    return counts, findings


def elf(loads, relro=None, interp=False, e_type=ET_DYN, elf_class=2, machine=None, phnum=None):
    """the bytes of an ELF image with the given LOAD segments (offset, address, size, alignment, flags) and an optional GNU_RELRO (address, size)"""
    ident = b"\x7fELF" + bytes([elf_class, 1, 1]) + bytes(9)
    if elf_class == 1:
        m = EM_ARM if machine is None else machine
        headers = [PHDR32.pack(PT_INTERP, 0, 0, 0, 0, 0, 4, 1)] if interp else []
        headers += [PHDR32.pack(PT_LOAD, off, addr, addr, size, size, flags, align) for off, addr, size, align, flags in loads]
        if relro:
            headers.append(PHDR32.pack(PT_GNU_RELRO, relro[0], relro[0], relro[0], relro[1], relro[1], 4, 1))
        count = len(headers) if phnum is None else phnum
        head = HEADER32.pack(ident, e_type, m, 1, 0, HEADER32.size, 0, 0, HEADER32.size, PHDR32.size, count, 0, 0, 0)
        return head + b"".join(headers)
    m = EM_AARCH64 if machine is None else machine
    headers = [PHDR64.pack(PT_INTERP, 4, 0, 0, 0, 0, 0, 1)] if interp else []
    headers += [PHDR64.pack(PT_LOAD, flags, off, addr, addr, size, size, align) for off, addr, size, align, flags in loads]
    if relro:
        headers.append(PHDR64.pack(PT_GNU_RELRO, 4, relro[0], relro[0], relro[0], relro[1], relro[1], 1))
    count = len(headers) if phnum is None else phnum
    head = HEADER64.pack(ident, e_type, m, 1, 0, HEADER64.size, 0, 0, HEADER64.size, PHDR64.size, count, 0, 0, 0)
    return head + b"".join(headers)


def self_test():
    p64, p32 = ABIS["arm64-v8a"]["page"], ABIS["armeabi-v7a"]["page"]
    good64 = [(0, 0, 0x1000, p64, 4), (0x1000, 0x5000, 0x2000, p64, 5), (0x3000, 0xB000, 0x3000, p64, 6)]
    good32 = [(0, 0, 0x1000, p32, 4), (0x1000, 0x2000, 0x1000, p32, 5), (0x2000, 0x4000, 0x2000, p32, 6)]
    cases = {
        "arm64 aligned": ("arm64-v8a", [("lib/libgood.so", elf(good64))], None),
        "arm64 4 KB": ("arm64-v8a", [("libfour.so", elf([(0, 0, 0x1000, 4096, 4), (0x1000, 0x1000, 0x1000, 4096, 5)]))], "aligned to 4096 bytes"),
        "arm64 8 KB": ("arm64-v8a", [("libeight.so", elf([(0, 0, 0x1000, 8192, 4)]))], "aligned to 8192 bytes"),
        "arm64 offset": ("arm64-v8a", [("liboffset.so", elf([(0x1000, 0x2000, 0x1000, p64, 4)]))], "differ modulo"),
        "arm64 RELRO before data": ("arm64-v8a", [("librelro.so", elf(good64, relro=(0xB000, 0x800)))], "GNU_RELRO ends at 0xb800"),
        "arm64 RELRO at end of LOAD": ("arm64-v8a", [("librelroend.so", elf(good64, relro=(0xD000, 0x1000)))], None),
        "arm64 RELRO on 16 KB boundary": ("arm64-v8a", [("librelropage.so", elf(good64[:2] + [(0x3000, 0xB000, 0x9000, p64, 6)], relro=(0xB000, 0x5000)))], None),
        "arm64 only executable": ("arm64-v8a", [("jage", elf(good64, interp=True))], "no ELF shared object"),
        "arm64 misaligned executable": ("arm64-v8a", [("libgood.so", elf(good64)), ("player", elf([(0, 0, 0x1000, 4096, 5)], interp=True))], "player: LOAD segment 0"),
        "arm64 truncated": ("arm64-v8a", [("libcut.so", elf(good64, phnum=40))], "lies outside the file"),
        "arm64 given 32-bit": ("arm64-v8a", [("libgood.so", elf(good64)), ("lib32.so", elf(good32, elf_class=1))], "not a 64-bit little-endian"),
        "arm64 wrong machine": ("arm64-v8a", [("libx64.so", elf(good64, machine=62))], "ELF machine 62 does not match arm64-v8a"),
        "arm64 probes and objects skipped": ("arm64-v8a", [("libgood.so", elf(good64)), ("CMakeFiles/a.out", elf([(0, 0, 0x1000, 4096, 5)])),
                                                           ("android-apk/out-a/apk/lib/armeabi-v7a/lib32.so", elf(good32, elf_class=1)),
                                                           ("x.o", elf([(0, 0, 0x1000, 4096, 5)], e_type=1)), ("libx.a", b"!<arch>\n")], None),
        "arm32 aligned": ("armeabi-v7a", [("lib/libgood32.so", elf(good32, elf_class=1))], None),
        "arm32 2 KB": ("armeabi-v7a", [("libtwo.so", elf([(0, 0, 0x1000, 2048, 4)], elf_class=1))], "aligned to 2048 bytes, under 4096"),
        "arm32 RELRO before data": ("armeabi-v7a", [("librelro32.so", elf(good32, relro=(0x4000, 0x800), elf_class=1))], "GNU_RELRO ends at 0x4800, not 4 KB aligned"),
        "arm32 RELRO on 4 KB boundary": ("armeabi-v7a", [("librelro32ok.so", elf(good32, relro=(0x4000, 0x1000), elf_class=1))], None),
        "arm32 given 64-bit": ("armeabi-v7a", [("lib64.so", elf(good64))], "not a 32-bit little-endian"),
        "arm32 wrong machine": ("armeabi-v7a", [("libx86.so", elf(good32, elf_class=1, machine=3))], "ELF machine 3 does not match armeabi-v7a"),
    }
    failures = []
    for name, (abi, files, expected) in cases.items():
        with temp_dir("check-elf-alignment") as tmp:
            for rel, data in files:
                path = pathlib.Path(tmp) / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(data)
            _, findings = check_tree(pathlib.Path(tmp), abi=abi)
        if expected is None and findings:
            failures.append(f"{name}: unexpected findings {findings}")
        elif expected is not None and not any(expected in f for f in findings):
            failures.append(f"{name}: no finding with '{expected}' in {findings}")
    for failure in failures:
        print(f"self-test failed: {failure}")
    if not failures:
        print(f"check_elf_alignment.py self-test: {len(cases)} cases, every finding is found, aligned images have none")
    return 1 if failures else 0


def main():
    p = argparse.ArgumentParser(prog="check_elf_alignment.py", add_help=True)
    p.add_argument("--abi", choices=sorted(ABIS), default="arm64-v8a")
    p.add_argument("--self-test", action="store_true")
    p.add_argument("directory", nargs="?")
    o = p.parse_args()
    if o.self_test:
        return self_test()
    if not o.directory or not pathlib.Path(o.directory).is_dir():
        print(__doc__.splitlines()[-1])
        return 2
    root = pathlib.Path(o.directory)
    counts, findings = check_tree(root, abi=o.abi)
    for line in findings:
        print(line)
    if not findings:
        page = ABIS[o.abi]["page"]
        print(f"check_elf_alignment ({o.abi}): {counts['shared object']} shared objects and {counts['executable']} executables, every LOAD segment aligned to {page} bytes")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
