#!/usr/bin/env python3
"""The programs inside a NuGet package, for .github/sign-mac.sh.

  take <package> <folder>        writes every Mach-O program of the package below the folder and prints its name in the package
  put <package> <folder> <name>  puts that file from the folder back into the package

put leaves out the package's own signature, which covers the old bytes. Every other entry keeps its content, place, date and mode, so the
same files make the same package."""
import os
import pathlib
import shutil
import sys
import zipfile

THIN, FAT, PROGRAM = b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe", 2


def is_program(package, entry):
    with package.open(entry) as f:
        head = f.read(20)
        if head[:4] == FAT and int.from_bytes(head[4:8], "big") < 20:
            head = package.read(entry)[int.from_bytes(head[16:20], "big"):][:16]
    return head[:4] == THIN and int.from_bytes(head[12:16], "little") == PROGRAM


def take(path, folder):
    with zipfile.ZipFile(path) as package:
        for entry in package.infolist():
            if is_program(package, entry):
                package.extract(entry, folder)
                print(entry.filename)


def put(path, folder, name):
    made = path.with_name(path.name + ".new")
    with zipfile.ZipFile(path) as old, zipfile.ZipFile(made, "w") as new:
        old.getinfo(name)
        for entry in old.infolist():
            if entry.filename == ".signature.p7s":
                continue
            kept = zipfile.ZipInfo(entry.filename, entry.date_time)
            kept.compress_type, kept.create_system = entry.compress_type, entry.create_system
            new.writestr(kept, (folder / name).read_bytes() if entry.filename == name else old.read(entry), compresslevel=9)
            kept.external_attr = entry.external_attr  # after the write, which gives an entry without a mode one of its own
    shutil.copymode(path, made)
    os.replace(made, path)


if __name__ == "__main__":
    command, package, folder = sys.argv[1], pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3])
    take(package, folder) if command == "take" else put(package, folder, sys.argv[4])
