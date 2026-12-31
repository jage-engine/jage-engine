#!/usr/bin/env python3
"""The engine as the one archive a person unpacks and starts (manual 01, "The engine as one zip"), made from the full package of this system.
Linux: engine_zip.py [--release] --linux-launcher <file> <full engine archive> <folder> prints the path of JAGE-<version>-linux.tar.xz.
The engine and its signed manifest stay together. The names check reads the unpacked folder. On macOS and Windows the tool makes a zip:
Unpacks the archive, lets its own engine write the application (jage engine app) and packs that: JAGE-<version>-macos.zip holds JAGE.app, JAGE-<version>-windows.zip
the folder JAGE with JAGE.exe. The version is the one share/jage/engine.json names without its commit. JAGE.app is sealed ad hoc as io.jage.engine, since a release
engine refuses its own app without a seal; the zip is unpacked again and a seal that does not verify removes it. A release signs what it holds anew.
With --export-feed the unpacked engine also installs the macOS export package of that folder feed, or the zip is removed.
A zip without the licence texts of the software in it fails, and so does a Windows zip
with a file by Microsoft that no text of share/jage/licences covers, which the first start asks about (manual 28, "Files by Microsoft").
Every name in the zip is read (tools/gates/internal_names.py --package): a new name of ours removes it and fails; --release, for the zip that is given out, also
refuses the names a ticket still owes. The open tree holds no lists of names, so there the read is left out, says so and is made before the release is published. JAGE_ZIP_RELEASE=1 stands for --release where a job calls this. Beside the zip lies <zip>.sha256, as shasum -c reads it.
With --release the archive itself stays too, for a direct install: JAGE-<version>-<system>.jageexport and its .sha256, held to the same names.
Usage: engine_zip.py [--release] [--export-feed <folder>] <full engine archive> <folder>    prints the zip's path. Exit 1 with the reason."""
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import zipfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from full_package_walk import EXE, MACOS, fail, unpack  # noqa: E402
from test_temp import temp_dir  # noqa: E402
import unpack_zip  # noqa: E402

README = pathlib.Path(__file__).resolve().parents[2] / "cli/readme"  # windows.txt and linux.txt, the README.txt in the folder JAGE
DATE = 315619200  # 1980-01-02 UTC, a day after the first date a zip can hold, for every time zone


def pack_linux(folder, launcher, out):
    """Keep the modes and relative links, discard the packing machine's names, ids and times."""
    for name in ("JAGE", "JAGE.png", "README.txt"):
        if os.path.lexists(folder / name):
            fail(f"the package already holds {name} beside the engine")
    icon = pathlib.Path(__file__).resolve().parents[2] / "templates/logo-kit/png/jage-mark-256.png"
    for source, name, mode in ((launcher, "JAGE", 0o755), (icon, "JAGE.png", 0o644), (README / "linux.txt", "README.txt", 0o644)):
        shutil.copyfile(source, folder / name)
        (folder / name).chmod(mode)
    def fixed(info):
        info.mtime, info.uid, info.gid = DATE, 0, 0
        info.uname = info.gname = ""
        if info.isdir():
            info.mode = 0o755
        return info

    with tarfile.open(out, "w:xz", preset=3, dereference=False) as tar:
        tar.add(folder, arcname="JAGE", filter=fixed)


def pack_folder(folder, out):
    """every file below `folder` under its name, sorted and with one date, so the same files make the same zip"""
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for file in sorted(p for p in folder.rglob("*") if p.is_file()):
            entry = zipfile.ZipInfo(file.relative_to(folder.parent).as_posix(), (1980, 1, 2, 0, 0, 0))
            entry.compress_type = zipfile.ZIP_DEFLATED
            entry.external_attr = 0o644 << 16
            with file.open("rb") as source, z.open(entry, "w") as target:
                while block := source.read(1 << 20):
                    target.write(block)


def one_date(folder):
    """the date of the Windows zip on every file, folder and link, so the same engine makes the same zip"""
    for path in sorted(folder.rglob("*"), reverse=True):
        os.utime(path, (DATE, DATE), follow_symlinks=False)
    os.utime(folder, (DATE, DATE))


def longest_below_downloads(zipped):
    """how long the longest path gets when Explorer unpacks the zip in the Downloads folder of a person with a long account name"""
    with zipfile.ZipFile(zipped) as made:
        longest = max(made.namelist(), key=len)
    return len("C:\\Users\\") + 20 + len("\\Downloads\\") + len(zipped.stem) + 1 + len(longest), longest


# how another maker's library in the engine's bin folder begins, and the name its notice has
NOTICED = {"dxcompiler": "DirectX Shader Compiler", "libdxcompiler": "DirectX Shader Compiler", "dxil": "DirectX Shader Compiler", "slang": "Slang", "libslang": "Slang", "d3d12core": "DirectX 12 Agility SDK runtime"}


def missing_notice(zipped):
    """what the zip lacks of the licence texts `jage notices` prints, empty when they are complete"""
    if zipped.is_dir():
        notice = zipped / "JAGE/engine/share/jage/THIRD_PARTY_NOTICES.txt"
        if not notice.is_file():
            return "it holds no share/jage/THIRD_PARTY_NOTICES.txt"
        names = {p.name for p in zipped.rglob("*.so*") if p.is_file()}
        return missing_libraries(names, notice.read_text(encoding="utf-8"))
    with zipfile.ZipFile(zipped) as z:
        names = z.namelist()
        text = next((n for n in names if n.endswith("share/jage/THIRD_PARTY_NOTICES.txt")), None)
        if text is None:
            return "it holds no share/jage/THIRD_PARTY_NOTICES.txt"
        said = z.read(text).decode("utf-8")
    held = {n.rsplit("/", 1)[-1] for n in names if n.lower().endswith((".dll", ".dylib"))}
    return missing_libraries(held, said)


def missing_libraries(held, said):
    return "; ".join(f"{file} has no notice named {name}" for file in sorted(held) for start, name in NOTICED.items() if file.lower().startswith(start) and f"\n{name} " not in said)


# the maker in the version resource of a Windows program or library
MICROSOFT = re.compile(re.escape("CompanyName".encode("utf-16-le")) + rb"\0{2,6}" + re.escape("Microsoft Corporation".encode("utf-16-le")))


def missing_terms(zipped):
    """what a Windows zip lacks of the texts a person agrees to at the first start (jage_agreed_terms in cmake/JageThirdParty.cmake), empty when they are complete"""
    with zipfile.ZipFile(zipped) as z:
        files = {n.split("/engine/", 1)[-1]: n for n in z.namelist() if not n.endswith("/")}
        where = "share/jage/licences/"
        if where + "terms.json" not in files:
            return f"it holds no {where}terms.json"
        index = json.loads(z.read(files[where + "terms.json"]))
        lacking, hashes = [], ""
        for text in index["texts"]:
            body = z.read(files[where + text["file"]]) if where + text["file"] in files else b""
            if not body.strip():
                lacking.append(f"the text {where}{text['file']} is missing or empty")
            hashes += hashlib.sha256(body).hexdigest() + "\n"
        if hashlib.sha256(hashes.encode()).hexdigest() != index["hash"]:
            lacking.append("the texts are not those of the hash in terms.json")
        covers = {c.lower() for text in index["texts"] for c in text["covers"]}
        held = {c for c in covers for rel in files if (rel.lower().startswith(c) if c.endswith("/") else rel.lower().rsplit("/", 1)[-1] == c)}
        lacking += [f"terms.json covers {c}, which the zip does not hold" for c in sorted(covers - held)]
        folders = tuple(c for c in covers if c.endswith("/"))
        for rel in sorted(files):
            name = rel.lower()
            if name.endswith((".dll", ".exe")) and not name.startswith(folders) and name.rsplit("/", 1)[-1] not in covers and MICROSOFT.search(z.read(files[rel])):
                lacking.append(f"{rel} is a file by Microsoft that no text covers")
    return "; ".join(lacking)


def seal(app):
    """the ad hoc signature over the whole app, without a time stamp, so the same files get the same bytes"""
    done = subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", "--identifier", "io.jage.engine", str(app)], capture_output=True, text=True, errors="replace")
    if done.returncode != 0:
        fail(f"codesign did not seal {app.name}: {done.stderr.strip()}")


def pack_app(app, zipped):
    one_date(app)
    subprocess.run(["/usr/bin/ditto", "-c", "-k", "--norsrc", "--noextattr", "--keepParent", str(app), str(zipped)], check=True)


def check_seal(zipped, export_feed=None):
    """the app as a person unpacks it: its seal verifies and, with a feed, its engine installs an export package; else the zip is removed"""
    with temp_dir("jage-seal") as made:
        unpacked = pathlib.Path(made) / "unpacked"
        unpack(zipped, unpacked)
        app = unpacked / "JAGE.app"
        done = subprocess.run(["/usr/bin/codesign", "--verify", "--deep", "--strict", str(app)], capture_output=True, text=True, errors="replace")
        if done.returncode != 0:
            zipped.unlink()
            fail(f"the app in {zipped.name} has no seal that verifies, so the zip was removed: {done.stderr.strip()}")
        if export_feed is None:
            return
        env = dict(os.environ, JAGE_EXPORT_HOME=str(pathlib.Path(made) / "exports"))
        jage = app / "Contents/Resources/engine/bin/jage"
        done = subprocess.run([str(jage), "export", "install", "macos", "--from", str(export_feed)], env=env, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if done.returncode != 0:
            zipped.unlink()
            fail(f"the engine in {zipped.name} installs no export package, so the zip was removed: {done.stdout}{done.stderr}")


def give_out(made, release, unpacked=None):
    """writes <file>.sha256 beside a file a person gets; one with a name of ours in it is removed and ends the job"""
    tools = pathlib.Path(__file__).resolve().parents[1]
    scan = [sys.executable, "-X", "utf8", "-I", str(tools / "gates/internal_names.py"), "--package", str(unpacked or made)] + (["--release"] if release else [])
    if not (tools / "internal").is_dir():
        print(f"{made.name}: the lists of names are not in this tree, so nobody read the archive for them", file=sys.stderr)
    elif subprocess.run(scan, stdout=sys.stderr).returncode != 0:
        made.unlink()
        fail(f"{made.name} carries a name of ours, listed above, and was removed")
    sha = hashlib.sha256()
    with made.open("rb") as source:
        while block := source.read(1 << 20):
            sha.update(block)
    made.with_name(made.name + ".sha256").write_bytes(f"{sha.hexdigest()}  {made.name}\n".encode())


def main():
    release = "--release" in sys.argv[1:] or os.environ.get("JAGE_ZIP_RELEASE") == "1"
    args = [a for a in sys.argv[1:] if a != "--release"]
    launcher = None
    if "--linux-launcher" in args[:-1]:
        at = args.index("--linux-launcher")
        launcher = pathlib.Path(args[at + 1]).resolve()
        del args[at:at + 2]
    export_feed = None
    if "--export-feed" in args[:-1]:
        at = args.index("--export-feed")
        export_feed = pathlib.Path(args[at + 1]).resolve()
        del args[at:at + 2]
    if len(args) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    if sys.platform == "linux":
        if not launcher or not launcher.is_file() or export_feed:
            fail("the Linux archive needs --linux-launcher with the built start program")
    elif launcher or not (MACOS or os.name == "nt"):
        fail("the desktop archive is made on its own system")
    archive, out = pathlib.Path(args[0]).resolve(), pathlib.Path(args[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="jage-zip-", dir=out) as tmp:
        work = pathlib.Path(tmp)
        folder = work / "package"
        if launcher:
            errors = unpack_zip.unpack(archive, folder)
            if errors:
                fail("\n".join(errors))
            if sorted(p.name for p in folder.iterdir()) != ["engine", "jage-export.json", "jage-export.sig"]:
                fail("the Linux archive needs the full package with its signed manifest under the present names")
        else:
            unpack(archive, folder)
        engine = folder / "engine"
        version = json.loads((engine / "share/jage/engine.json").read_text(encoding="utf-8"))["version"].split("+")[0]
        if launcher:
            made = out / f"JAGE-{version}-linux.tar.xz"
            made.with_name(made.name + ".sha256").unlink(missing_ok=True)
            pack_linux(folder, launcher, made)
            checked = work / "checked"
            unpack(made, checked)
            if lacking := missing_notice(checked):
                made.unlink()
                fail(f"the Linux archive lacks licence texts and was removed: {lacking}")
            give_out(made, release, checked)
            print(made)
            return 0
        done = subprocess.run([str(engine / "bin" / ("jage" + EXE)), "engine", "app", "--out", str(work)], capture_output=True, text=True, encoding="utf-8", errors="replace")
        if done.returncode != 0:
            fail(f"jage engine app failed with exit {done.returncode}:\n{done.stdout}{done.stderr}")
        zipped = out / f"JAGE-{version}-{'macos' if MACOS else 'windows'}.zip"
        package = zipped.with_suffix(".jageexport")
        for old in (zipped, package):
            old.unlink(missing_ok=True)
            old.with_name(old.name + ".sha256").unlink(missing_ok=True)
        if MACOS:
            seal(work / "JAGE.app")
            pack_app(work / "JAGE.app", zipped)
        else:
            (work / "JAGE/README.txt").write_text((README / "windows.txt").read_text(encoding="utf-8"), encoding="utf-8", newline="\r\n")
            pack_folder(work / "JAGE", zipped)
            length, longest = longest_below_downloads(zipped)
            print(f"longest path below a Downloads folder: {length} of 259 characters, {longest}", file=sys.stderr)
            if length > 259:
                zipped.unlink()
                fail("Windows cannot unpack the zip in the Downloads folder: a path in it is too long, named above")
    if lacking := missing_notice(zipped):
        zipped.unlink()
        fail(f"the zip lacks licence texts and was removed: {lacking}")
    if os.name == "nt" and (lacking := missing_terms(zipped)):
        zipped.unlink()
        fail(f"the zip lacks texts its first start asks about and was removed: {lacking}")
    if MACOS:
        check_seal(zipped, export_feed)
    give_out(zipped, release)
    if release:
        shutil.copyfile(archive, package)
        give_out(package, release)
    print(zipped)
    return 0


if __name__ == "__main__":
    sys.exit(main())
