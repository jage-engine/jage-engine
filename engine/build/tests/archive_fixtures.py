"""The archive fixtures of build.archive (manual 28, "Downloads and archives"), written by Python's own zipfile and tarfile.

archive_fixtures.py <out folder>

tree.zip and tree.tar.gz hold one tree below the folder tool-1.0: a file, an executable, a file link and a folder link, a nested
folder, a name longer than a ustar header holds (a pax record in the tar), and in the tar a hard link that the zip holds as a file.
Both are byte-identical on every run: fixed times, owners and modes, gzip without a name or a time.
"""
import gzip
import io
import sys
import tarfile
import zipfile

TOP = "tool-1.0"
RUN = b"#!/bin/sh\necho run\n"  # lint: script-bytes of the checked-in archives, never run
DATA = bytes((i * 7 % 251) ^ (i >> 9) & 0xFF for i in range(100000))
LONG = "lib/nested/deep/" + "a" * 90 + ".txt"
FILES = [("README.txt", b"a file\n", 0o644), ("bin/run", RUN, 0o755), ("bin/run-copy", RUN, 0o755), ("lib/nested/deep/data.bin", DATA, 0o644), (LONG, b"long\n", 0o644)]
FOLDERS = ["", "bin", "lib", "lib/nested", "lib/nested/deep"]
LINKS = [("bin/run-link", "run"), ("lib/current", "nested")]


def write_zip(path):
    with zipfile.ZipFile(path, "w") as z:
        for folder in FOLDERS:
            info = zipfile.ZipInfo(f"{TOP}/{folder}/".replace("//", "/"), (1980, 1, 1, 0, 0, 0))
            info.create_system = 3
            info.external_attr = (0o040755 << 16) | 0x10
            z.writestr(info, b"")
        for name, data, mode in FILES:
            info = zipfile.ZipInfo(f"{TOP}/{name}", (1980, 1, 1, 0, 0, 0))
            info.create_system = 3
            info.external_attr = (0o100000 | mode) << 16
            info.compress_type = zipfile.ZIP_DEFLATED
            z.writestr(info, data)
        for name, target in LINKS:
            info = zipfile.ZipInfo(f"{TOP}/{name}", (1980, 1, 1, 0, 0, 0))
            info.create_system = 3
            info.external_attr = 0o120777 << 16
            z.writestr(info, target.encode())


def tar_info(name, kind, mode):
    info = tarfile.TarInfo(f"{TOP}/{name}".rstrip("/"))
    info.type = kind
    info.mode = mode
    info.mtime = 0
    info.uid = info.gid = 0
    info.uname = info.gname = ""
    return info


def write_tar_gz(path):
    raw = io.BytesIO()
    with tarfile.open(fileobj=raw, mode="w", format=tarfile.PAX_FORMAT) as t:
        for folder in FOLDERS:
            t.addfile(tar_info(folder, tarfile.DIRTYPE, 0o755))
        for name, data, mode in FILES:
            if name == "bin/run-copy":
                info = tar_info(name, tarfile.LNKTYPE, mode)
                info.linkname = f"{TOP}/bin/run"
                t.addfile(info)
                continue
            info = tar_info(name, tarfile.REGTYPE, mode)
            info.size = len(data)
            t.addfile(info, io.BytesIO(data))
        for name, target in LINKS:
            info = tar_info(name, tarfile.SYMTYPE, 0o777)
            info.linkname = target
            t.addfile(info)
    with open(path, "wb") as f, gzip.GzipFile(filename="", fileobj=f, mode="wb", mtime=0) as g:
        g.write(raw.getvalue())


if __name__ == "__main__":
    out = sys.argv[1]
    write_zip(f"{out}/tree.zip")
    write_tar_gz(f"{out}/tree.tar.gz")
