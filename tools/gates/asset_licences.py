#!/usr/bin/env python3
"""Check the staged files of JAGE Indie against docs/licensing/assets.tsv. In the source tree use tools/open/export.py --audit."""
import pathlib
import subprocess
import sys

TABLE = "docs/licensing/assets.tsv"
HEADER = "path\tgit_blob\tlicence\tsource"
BLOCKED = {"NOASSERTION", "LicenseRef-Proprietary"}
TERMS = BLOCKED | {"Apache-2.0", "CC0-1.0", "CC-BY-3.0", "CC-BY-4.0", "OFL-1.1", "Unicode-3.0", "LicenseRef-JAGE-Logo", "LicenseRef-JAGE-Pictures"}
TYPES = frozenset("""
    png jpg jpeg tif tiff bmp svg gif ico icns webp avif exr hdr ppm pgm tga ktx ktx2 dds rgba psd
    bin dat raw f32 f64 u8 u16 u32 glb gltf fbx obj mtl vox wood jagear animrewind figcraft
    ttf otf woff woff2 wav flac mp3 ogg mp4 mov webm dll exe pdb dxil spv wasm zip gz pdf
    cer crl pem key p12 der
""".split())
ICON_DATA = "engine/platform/icon/app_icon_data.cpp"
FONT = "tools/fuzz/seeds/font/"
CREDITS = "docs/licensing/credits.md"
NOTICES = {
    "CC-BY-3.0": (CREDITS, "engine/renderer/tests/fixtures/skin/LeePerrySmith/LeePerrySmith_License.txt"),
    "CC-BY-4.0": (CREDITS, "engine/ui/tests/fixtures/pictures/LICENSE-Twemoji.txt"),
    "Unicode-3.0": ("docs/licensing/third-party/Unicode-3.0.txt",),
    "LicenseRef-JAGE-Pictures": (CREDITS,),
    "LicenseRef-JAGE-Logo": ("templates/logo-kit/README.md", "engine/platform/icon/brand/OFL-TitilliumWeb.txt", "templates/logo-kit/OFL-TitilliumWeb.txt"),
}


def named(path):
    return path == ICON_DATA or path.rsplit(".", 1)[-1].lower() in TYPES


def binary(data):
    if b"\0" in data:
        return True
    try:
        data.decode("utf-8")
    except UnicodeDecodeError:
        return True
    return False


def inventory(entries, read):
    """The blob of every asset, including binaries with no extension and text pictures."""
    assets = {path: blob for path, blob in entries.items() if named(path)}
    other = {blob for path, blob in entries.items() if path not in assets}
    binaries = {blob for blob, data in read(other).items() if binary(data)}
    assets.update((path, blob) for path, blob in entries.items() if blob in binaries)
    return assets


def check(assets, files, table):
    """Errors in the table and files without a release grant, kept separate for a coverage check."""
    bad, blocked, seen, required = [], [], set(), set()
    try:
        lines = table.decode("utf-8").splitlines()
    except UnicodeDecodeError:
        return [f"{TABLE}: expected UTF-8"], []
    if not lines or lines[0] != HEADER:
        return [f"{TABLE}: missing table or wrong header"], []
    for line, row in enumerate(lines[1:], 2):
        fields = row.split("\t")
        where = f"{TABLE}:{line}"
        if len(fields) != 4 or not all(f.strip() == f and f for f in fields):
            bad.append(f"{where}: expected path, Git blob, licence and source")
            continue
        path, blob, licence, source = fields
        if path in seen:
            bad.append(f"{where}: duplicate {path}")
        seen.add(path)
        if path not in assets:
            bad.append(f"{where}: no such asset {path}")
        elif assets[path] != blob:
            bad.append(f"{where}: {path} changed, review {assets[path]}")
        if licence not in TERMS or source.lower() in ("-", "unknown", "none", "n/a"):
            bad.append(f"{where}: {path} needs a known licence and a source")
        if licence in BLOCKED:
            blocked.append(f"{path}: {licence}, {source}")
        if path.startswith(("templates/logo-kit/", "engine/platform/icon/")) and licence != "LicenseRef-JAGE-Logo":
            bad.append(f"{where}: {path} needs the JAGE logo terms")
        required.update(NOTICES.get(licence, ()))
        if path.startswith(FONT):
            required.update(FONT + name for name in ("NOTICE.txt", "OFL-Noto.txt", "LICENSE-Roboto.txt"))
        if path == "engine/assets/tests/fixtures/font/STIXGeneral.otf":
            required.add("engine/assets/tests/fixtures/font/STIX-LICENSE.txt")
    bad.extend(f"{path}: no row in {TABLE}" for path in sorted(assets.keys() - seen))
    bad.extend(f"{path}: missing notice" for path in sorted(required.difference(files)))
    return bad, blocked


def contents(git, root, blobs):
    """Read Git blobs by ID with a single cat-file call."""
    wanted, data = sorted(set(blobs)), {}
    out = git(root, "cat-file", "--batch", data="".join(b + "\n" for b in wanted).encode())
    at = 0
    for blob in wanted:
        end = out.index(b"\n", at)
        size = int(out[at:end].split()[2])
        data[blob] = out[end + 1:end + 1 + size]
        at = end + 2 + size
    return data


def main():
    root = pathlib.Path(__file__).resolve().parents[2]
    if (root / "tools/internal").exists():
        sys.exit("Run tools/open/export.py --audit in the source tree")
    rows = subprocess.check_output(["git", "ls-files", "-s", "-z"], cwd=root)
    entries = {}
    for row in rows.decode().split("\0")[:-1]:
        fields, path = row.split("\t", 1)
        mode, blob, stage = fields.split()
        if stage != "0" or mode not in ("100644", "100755"):
            sys.exit(f"{path}: expected a staged file")
        entries[path] = blob
    def git(folder, *args, data):
        return subprocess.check_output(["git", *args], cwd=folder, input=data)

    def read(blobs):
        return contents(git, root, blobs)

    assets = inventory(entries, read)
    table = read([entries[TABLE]])[entries[TABLE]] if TABLE in entries else b""
    bad, blocked = check(assets, entries, table)
    for problem in bad + blocked:
        print(problem)
    print(f"asset licences: {len(assets)} assets, {len(bad)} findings, {len(blocked)} without a release grant")
    return int(bool(bad or blocked))


if __name__ == "__main__":
    sys.exit(main())
