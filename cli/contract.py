"""cli.contract: the tool contract holds (manual 02, "The tool contract"). Usage: contract.py <jage> <engine.json of the build> <jage_standin_adb>.

(a) every command line of every feature runs against a fixture home and a fixture project, exits 0 and its output holds every member of its
    shape with its type, and every member path has a value in at least one line of its id; the floor holds in the live answer;
(b) the last entry of history.json equals the shape files member by member;
(c) every entry of the history is a superset of the one before it;
(d) kToolContract.minor is the number of entries less one, its major the folder's, and engine.json carries the code's number."""
import hashlib
import io
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tarfile
import zipfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools" / "ci"))
from test_temp import remove_tree, temp_dir  # noqa: E402

root = pathlib.Path(__file__).resolve().parents[1]
jage = os.path.abspath(sys.argv[1])
engine_json = pathlib.Path(sys.argv[2])
standin_adb = pathlib.Path(sys.argv[3]).resolve()
findings = []
# the export package's platform: one this build has no own runtime of, which would count as installed
EXPORT = "windows" if sys.platform.startswith("linux") else "linux"


def utf8(text):
    """the bytes of a fixture file: UTF-8 with the line ends the text holds, on every host"""
    return text.encode("utf-8")


def flatten(shape, path, out):
    if isinstance(shape, dict):
        if path:
            out[path] = "object"
        for name, member in shape.items():
            flatten(member, f"{path}.{name}" if path else name, out)
    elif isinstance(shape, list):
        out[path] = "array"
        if len(shape) == 1:
            flatten(shape[0], path + "[]", out)
        else:
            findings.append(f"{path}: an array's shape is one element, not {len(shape)}")
    else:
        out[path] = shape


def type_of(value):
    if isinstance(value, bool):
        return "boolean"
    if isinstance(value, int):
        return "integer"
    if isinstance(value, float):
        return "number"
    if isinstance(value, str):
        return "string"
    if isinstance(value, list):
        return "array"
    if isinstance(value, dict):
        return "object"
    return "null"


def values_at(value, parts):
    """Every value at a member path; an array's element part [] fans out over its elements."""
    found = [value]
    for part in parts:
        step = []
        for v in found:
            if part == "[]":
                step.extend(v if isinstance(v, list) else [])
            elif isinstance(v, dict) and part in v:
                step.append(v[part])
            elif isinstance(v, dict):
                step.append(KeyError)
        found = step
    return found


def split_path(path):
    parts = []
    for word in path.split("."):
        name = word.replace("[]", "")
        if name:
            parts.append(name)
        parts.extend(["[]"] * word.count("[]"))
    return parts


def check_output(feature, members, output, seen):
    """Findings for one line's output; `seen` collects the member paths that had a value."""
    for path, want in members.items():
        if not isinstance(want, str):
            findings.append(f"{feature}: {path} has the type {want!r}, which is no string")
            continue
        marks = [m.strip() for m in want.split(",")]
        base = marks[0]
        if base not in ("string", "integer", "number", "boolean", "array", "object") or any(m not in ("open set", "or null") for m in marks[1:]):
            findings.append(f"{feature}: {path} has the type {want!r}, which no reader knows")
            continue
        nullable = "or null" in marks[1:]
        for v in values_at(output, split_path(path)):
            if v is KeyError:
                findings.append(f"{feature}: the output has no member {path}")
                continue
            seen.add(path)
            if v is None and nullable:
                continue
            if type_of(v) != base and not (base == "number" and type_of(v) == "integer"):
                findings.append(f"{feature}: {path} is {type_of(v)}, the shape says {want}")


def check_records(feature, args, stdout):
    """A --progress line writes nothing but records, one JSON object per line, the last one the answer (manual 02, "Progress records").
    A feature named for its progress (export.install.progress) writes step records too; the package commands write theirs when they read a feed or install (manual 45)."""
    lines = [line for line in stdout.splitlines() if line.strip()]
    for i, line in enumerate(lines):
        try:
            record = json.loads(line)
        except json.JSONDecodeError:
            findings.append(f"(a) {feature}: jage {' '.join(args)} writes a line that is no record: {line[:200]}")
            continue
        keys = set(record) if isinstance(record, dict) else set()
        last = i == len(lines) - 1
        if last and not {"ok", "seconds"} <= keys:
            findings.append(f"(a) {feature}: the last record has no ok and seconds: {line[:200]}")
        if not last and keys not in ({"progress"}, {"output"}):
            findings.append(f"(a) {feature}: a record before the last is neither progress nor output: {line[:200]}")
    if feature.endswith(".progress") and not any('"progress"' in line for line in lines):
        findings.append(f"(a) {feature}: jage {' '.join(args)} writes no progress record")


def last_line(text):
    lines = [line for line in text.splitlines() if line.strip()]
    return lines[-1] if lines else ""


env = dict(os.environ, JAGE_BATCH="1")


def run(*args, cwd, extra_env=None, binary=jage):
    return subprocess.run([binary, *args], capture_output=True, text=True, encoding="utf-8", errors="replace", cwd=cwd,
                          env=dict(env, **(extra_env or {})), timeout=600)


folders = sorted(p for p in (root / "cli" / "contract").iterdir() if p.is_dir() and p.name.startswith("v"))
contract = run("contract", "--json", cwd=root)
if contract.returncode != 0:
    print(f"cli.contract: jage contract --json exits {contract.returncode}: {contract.stdout.strip()[-400:]}")
    sys.exit(1)
answer = json.loads(contract.stdout)
# the floor, whatever the shape files of any major say
floor = {"contract.major": "integer", "contract.minor": "integer", "engine.version": "string", "engine.commit": "string"}
for path, want in floor.items():
    got = values_at(answer, split_path(path))
    if len(got) != 1 or got[0] is KeyError or type_of(got[0]) != want:
        print(f"cli.contract: the floor: jage contract --json has no {want} {path}: {contract.stdout.strip()[:400]}")
        sys.exit(1)
if "editor" not in answer.get("features", []):
    findings.append(f"the floor: jage contract --json does not list editor in features {answer.get('features')}")
major, minor = answer["contract"]["major"], answer["contract"]["minor"]
folder = root / "cli" / "contract" / f"v{major}"
if not folder.is_dir():
    findings.append(f"(d) the code's major is {major}, and cli/contract/v{major} does not exist")
    print("\n".join(findings))
    sys.exit(1)

shapes = {}
for f in sorted(folder.glob("*.json")):
    if f.name == "history.json":
        continue
    data = json.loads(f.read_text(encoding="utf-8"))
    if data.get("feature") != f.name[:-len(".json")]:
        findings.append(f"{f.name}: its feature member {data.get('feature')!r} is not its file name")
    members = {}
    flatten(data.get("members", {}), "", members)
    shapes[f.name[:-len(".json")]] = (data.get("command", ""), members)

if sorted(answer["features"]) != sorted(shapes):
    findings.append(f"jage contract lists the features {answer['features']}, the shape files of v{major} are {sorted(shapes)}")

# (b), (c), (d): the history
minors = json.loads((folder / "history.json").read_text(encoding="utf-8"))["minors"]
for i, entry in enumerate(minors):
    if entry.get("minor") != i:
        findings.append(f"(c) history entry {i} is numbered {entry.get('minor')}")
for before, after in zip(minors, minors[1:]):
    for fid, members in before["features"].items():
        if fid not in after["features"]:
            findings.append(f"(c) minor {after['minor']} drops the feature {fid} of minor {before['minor']}: a removal is a new major")
            continue
        for path, kind in members.items():
            now = after["features"][fid].get(path)
            if now != kind:
                findings.append(f"(c) minor {after['minor']} has {fid} {path} as {now!r}, minor {before['minor']} as {kind!r}: a removal or retype is a new major")
last = minors[-1]["features"] if minors else {}
for fid in sorted(set(last) | set(shapes)):
    if fid not in shapes:
        findings.append(f"(b) the last history entry has {fid}, which has no shape file")
    elif fid not in last:
        findings.append(f"(b) the shape file {fid}.json is not in the last history entry: add an entry and raise kToolContract.minor")
    elif last[fid] != shapes[fid][1]:
        findings.append(f"(b) {fid}: the last history entry {last[fid]} is not the shape file's {shapes[fid][1]}")
if minor != len(minors) - 1:
    findings.append(f"(d) kToolContract.minor is {minor}, the history of v{major} has {len(minors)} entries")
recorded = json.loads(engine_json.read_text(encoding="utf-8")).get("contract")
if recorded != {"major": major, "minor": minor}:
    findings.append(f"(d) {engine_json} has the contract {recorded}, the code {major}.{minor}")
for other in folders:
    if other != folder and not (other / "history.json").is_file():
        findings.append(f"{other.relative_to(root)}: an older major keeps its history.json")

# (a): every feature against a fixture home and project
with temp_dir("cli-contract") as work:
    work = pathlib.Path(work)
    home = {"JAGE_EXPORT_HOME": str(work / "home"), "JAGE_PACKAGES_DIR": str(work / "store"), "JAGE_TOOL_PINS": str(work / "tool-pins.json"), "ANDROID_HOME": "",
            "JAGE_STANDIN_ADB_TRANSCRIPT": str(root / "tools" / "android" / "adb_transcript.json"), "JAGE_STANDIN_ADB_SCENARIO": "devices",
            "JAGE_STANDIN_ADB_CALLS": str(work / "adb-calls.txt"), "JAGE_TEST_ADB": str(standin_adb)}
    # an SDK folder whose adb is the stand-in that replays the scenario devices of tools/android/adb_transcript.json
    sdk = work / "sdk"
    (sdk / "platform-tools").mkdir(parents=True)
    shutil.copy2(standin_adb, sdk / "platform-tools" / ("adb.exe" if os.name == "nt" else "adb"))
    # the android module's pins replaced by two small parts in a folder of archives, with a licence manifest of the fixture's own (manual 28, "Platform modules")
    archives = work / "archives"
    archives.mkdir()
    licence_text = "Fixture terms & conditions: accept them for yourself.\n"
    (archives / "repository.xml").write_bytes(utf8('<?xml version="1.0"?>\n<sdk:repository xmlns:sdk="http://example.invalid/sdk">'
                                                   '<license id="fixture-licence" type="text">Fixture terms &amp; conditions: accept them for yourself.\n</license></sdk:repository>\n'))
    with zipfile.ZipFile(archives / "tool-1.0.zip", "w") as z:
        z.writestr("pkg/source.properties", "Pkg.Revision=1.0\n")
        z.writestr("pkg/bin/run", "#!/bin/sh\n")
    with tarfile.open(archives / "kit-2.1.tar.gz", "w:gz") as t:
        for name, text in (("jdk/release", 'JAVA_VERSION="2.1"\n'), ("jdk/bin/java", "java stand-in\n")):
            data = text.encode()
            info = tarfile.TarInfo(name)
            info.size = len(data)
            t.addfile(info, io.BytesIO(data))

    def pinned(file, fmt, tool):
        data = (archives / file).read_bytes()
        return {"host": "", "url": f"http://127.0.0.1:9/{file}", "file": file, "sha256": hashlib.sha256(data).hexdigest(), "size": len(data), "unpacked": 64, "format": fmt, "strip": 1,
                "home_subpath": "", "tools": [tool]}
    parts = [{"id": "tool", "title": "Fixture tool", "version": "1.0", "licence": "fixture-licence", "folder": "fx/tool/1.0", "archives": [pinned("tool-1.0.zip", "zip", "bin/run")],
              "version_keys": [{"file": "source.properties", "key": "Pkg.Revision", "value": "1.0"}]},
             {"id": "kit", "title": "Fixture kit", "version": "2.1", "licence": "fixture-free", "folder": "fx/kit-2.1", "archives": [pinned("kit-2.1.tar.gz", "tar.gz", "bin/java")],
              "version_keys": [{"file": "release", "key": "JAVA_VERSION", "value": "2.1"}]}]
    licences = [{"id": "fixture-licence", "title": "Fixture licence", "terms_url": "https://example.invalid/terms", "accept": True},
                {"id": "fixture-free", "title": "Fixture free licence", "terms_url": "https://example.invalid/free", "accept": False}]
    (work / "tool-pins.json").write_bytes(utf8(json.dumps({"format": "jage-tool-pins", "version": 1, "modules": [
        {"platform": "android", "licence_source": "http://127.0.0.1:9/repository.xml", "licences": licences, "parts": parts}]})))
    accept = "fixture-licence=" + hashlib.sha256(licence_text.encode()).hexdigest()[:12]

    def unneeded_part():
        """a part folder no engine's needs file names, as an engine removed since left it"""
        old = work / "home" / "tools" / "fx" / "tool" / "0.9"
        (old / "bin").mkdir(parents=True, exist_ok=True)
        (old / "bin" / "run").write_bytes(utf8("old run\n"))
        (old / ".jage-part.json").write_bytes(utf8(json.dumps({"format": "jage-tool-part", "version": 1, "id": "tool", "part_version": "0.9", "files": 1, "bytes": 8})))
    runtime, feed, project = work / "runtime", work / "feed", work / "Fixture"
    runtime.mkdir()
    (runtime / "runtime.json").write_bytes(utf8(json.dumps({"platform": EXPORT, "commit": answer["engine"]["commit"], "shaders": "precompiled", "graphics": "none"}) + "\n"))
    (runtime / "jage-player").write_bytes(utf8("stand-in player"))
    packed = run("export", "pack", "--runtime", str(runtime), "--feed", str(feed), cwd=work, extra_env=home)
    if packed.returncode != 0:
        findings.append(f"fixture: jage export pack exits {packed.returncode}: {packed.stdout.strip()[-400:]}")
    # project packages: three package folders (sf-audio requires kit), projects whose dependencies have no lock yet and one with packages rows of before
    kit_range = {"from": "1.0.0", "below": "2.0.0"}
    for name, version, requires in (("kit", "1.4.0", []), ("sf-audio", "1.2.0", [{"name": "kit", "range": kit_range}]), ("sf-ui", "1.0.0", [])):
        (work / name / "assets").mkdir(parents=True)
        (work / name / "assets" / "note.txt").write_bytes(utf8(name))
        (work / name / "package.json").write_bytes(utf8(json.dumps({"name": name, "version": version, "display_name": name, "assets": "assets", "licence": "MIT", "dependencies": requires})))
    # a development folder of kit that package link serves in place of the locked one
    (work / "kit-dev" / "assets").mkdir(parents=True)
    (work / "kit-dev" / "assets" / "note.txt").write_bytes(utf8("kit in development"))
    (work / "kit-dev" / "package.json").write_bytes(utf8(json.dumps({"name": "kit", "version": "1.5.0-dev", "assets": "assets", "licence": "MIT"})))
    # tone, which requires kit, published into a folder feed of project packages
    tone, package_feed = work / "tone", work / "package-feed"
    (tone / "assets").mkdir(parents=True)
    (tone / "assets" / "note.txt").write_bytes(utf8("tone"))
    (tone / "package.json").write_bytes(utf8(json.dumps({"name": "tone", "version": "1.0.0", "licence": "MIT", "assets": "assets", "engine": {"compatible": {"from": "0.0.0-0", "below": "999.0.0"}},
                                                         "dependencies": [{"name": "kit", "range": kit_range}]})))
    for args in (("package", "pack", str(tone), "--out", str(work / "tone-1.0.0.jagepackage")), ("package", "publish", str(work / "tone-1.0.0.jagepackage"), "--feed", str(package_feed))):
        made = run(*args, cwd=work, extra_env=home)
        if made.returncode != 0:
            findings.append(f"fixture: jage {' '.join(args)} exits {made.returncode}: {made.stdout.strip()[-400:]}")
    # a folder whose package index is signed for a vendor class this user holds no key of: search names the class and reads nothing of it
    vendor_feed, token = work / "vendor-feed", work / "service.token"
    vendor_feed.mkdir()
    (vendor_feed / "packages.sig").write_bytes(utf8("0" * 128 + " nda:acme\n"))
    token.write_bytes(utf8("fixture-token\n"))
    # a feed token file is read only when its owner alone may read it (manual 28, "Feeds a user reads")
    if sys.platform == "win32":
        subprocess.run(["icacls", str(token), "/inheritance:r", "/grant:r", os.environ["USERNAME"] + ":F"], check=True, capture_output=True)
    else:
        os.chmod(token, 0o600)
    rows_of = lambda *names: [{"name": n, "path": f"../{n}"} for n in names]
    for folder, member, rows in (("Resolved", "dependencies", rows_of("kit", "sf-audio")),
                                 ("Fed", "dependencies", [{"name": "tone", "range": {"from": "1.0.0", "below": "2.0.0"}}] + rows_of("kit")),
                                 ("Unlocked", "dependencies", rows_of("kit", "sf-audio", "sf-ui")), ("Removing", "dependencies", rows_of("kit", "sf-audio", "sf-ui")),
                                 ("ByName", "dependencies", rows_of("kit")), ("ByRange", "dependencies", rows_of("kit")),
                                 ("Legacy", "packages", [{"name": "kit", "version": "1.4.0", "prefix": "kit", "path": "../kit"}, {"name": "sf-audio", "version": "1.2.0", "path": "../sf-audio"}])):
        made = run("new", folder, "--folder", str(work / folder), "--template", "empty", cwd=work, extra_env=home)
        if made.returncode != 0:
            findings.append(f"fixture: jage new {folder} exits {made.returncode}: {made.stdout.strip()[-400:]}")
            continue
        doc = json.loads((work / folder / "project.json").read_text(encoding="utf-8"))
        doc[member] = rows
        (work / folder / "project.json").write_bytes(utf8(json.dumps(doc)))

    # a project package folder with a gameplay module per {abi} layout folder and a file pack leaves out, its archive, and a copy of that with one changed byte
    pkg, layout = work / "kitpkg", "0123456789abcdef"
    archive, changed = work / "kitpkg-1.0.0.jagepackage", work / "changed.jagepackage"
    (pkg / "assets").mkdir(parents=True)
    (pkg / "assets" / "note.txt").write_bytes(utf8("a package asset"))
    (pkg / ".notes").write_bytes(utf8("left out"))
    (pkg / "native" / layout / "osx-arm64").mkdir(parents=True)
    (pkg / "native" / layout / "osx-arm64" / "libkit_rules.dylib").write_bytes(b"module JAGE-ABI-LAYOUT:" + layout.encode() + b" end")
    (pkg / "package.json").write_bytes(utf8(json.dumps({"name": "kitpkg", "version": "1.0.0", "licence": "MIT", "assets": "assets",
                                                        "engine": {"compatible": {"from": "0.0.0-0", "below": "999.0.0"}},
                                                        "modules": {"osx-arm64": ["native/{abi}/osx-arm64/libkit_rules.dylib"]}})))

    def change_archive_byte():
        data = bytearray(archive.read_bytes())
        with zipfile.ZipFile(archive) as z:
            info = z.getinfo("package/assets/note.txt")
        start = info.header_offset + 30 + len(info.filename.encode()) + len(info.extra)
        data[start] ^= 0xFF
        changed.write_bytes(bytes(data))

    def change_installed_file():
        players = sorted((work / "home").rglob("jage-player"))
        if not players:
            findings.append(f"fixture: the installed {EXPORT} package holds no jage-player to change")
        for f in players:
            f.write_bytes(utf8("a changed stand-in player"))

    sequence = work / "opening.sequence.json"
    sequence.write_bytes(utf8(json.dumps({"format": "jage-sequence", "version": 1, "duration_ns": 10, "frame_rate": 30,
                                          "tracks": [{"id": 1, "type": "unknown"}]})))

    # the command lines of each feature id, in order; a line with --progress is read from its last record
    runs = {
        "contract": [["contract", "--json"]],
        "new": [["new", "Fixture", "--folder", str(project), "--template", "empty"]],
        "new.progress": [["new", "FixtureProgress", "--folder", str(work / "FixtureProgress"), "--template", "2d", "--progress"]],
        "editor": [["editor", str(project), "--headless", "--frames", "1"]],
        "editor.created-from": [["editor", str(project), "--headless", "--frames", "1", "--created-from", "game"]],
        "editor.started-at": [["editor", str(project), "--headless", "--frames", "1", "--started-at", "1"]],
        "sequence.info": [["sequence", "info", str(sequence), "--json"]],
        "project.info": [["project", "info", str(project), "--json"]],
        "export.available": [["export", "available", "--from", str(feed), "--json"],
                             ["export", "available", "--from", str(feed), "--key-file", str(work / "no-such.key"), "--json"]],
        "export.available.local": [["export", "available", "--local", "--json"],
                                   ["export", "available", "--local", "--key-file", str(work / "no-such.key"), "--json"]],
        "export.install": [["export", "install", EXPORT, "--from", str(feed), "--json"]],
        "export.verify": [["export", "verify", EXPORT, "--json"], ["export", "verify", EXPORT, "--json"]],
        "export.remove": [["export", "remove", EXPORT, "--json"]],
        # with the fixture feed configured and EXPORT removed, its exports finding is a runnable one that --fix installs
        "doctor": [["doctor", "--platform", EXPORT, "--project", str(project), "--json"],
                   ["doctor", "--fix", "exports." + EXPORT, "--platform", EXPORT, "--json"]],
        "package.add": [["package", "add", "../kit", "--project", str(project), "--progress"],
                        ["package", "add", "../sf-audio", "--project", str(project), "--progress"],
                        ["package", "add", "tone", "--from", str(package_feed), "--project", str(work / "ByName"), "--progress"],
                        ["package", "add", "tone@1.0.0..2.0.0", "--from", str(package_feed), "--project", str(work / "ByRange"), "--progress"]],
        "package.list": [["package", "list", "--project", str(project), "--json"],
                         ["package", "list", "--project", str(work / "Legacy"), "--json"]],
        "package.resolve": [["package", "resolve", "--project", str(work / "Resolved"), "--progress"]],
        "package.link": [["package", "link", "kit", str(work / "kit-dev"), "--project", str(work / "Resolved"), "--json"],
                         ["package", "unlink", "kit", "--project", str(work / "Resolved"), "--json"]],
        "package.remove": [["package", "remove", "sf-ui", "--project", str(work / "Unlocked"), "--json"]],
        "package.remove.progress": [["package", "remove", "sf-ui", "--project", str(work / "Removing"), "--progress"]],
        "package.migrate": [["package", "migrate", "--project", str(work / "Legacy"), "--json"]],
        "package.update": [["package", "update", "--project", str(work / "Fed"), "--from", str(package_feed), "--progress"]],
        "package.restore": [["package", "restore", "--project", str(work / "Fed"), "--from", str(package_feed), "--from", "http://127.0.0.1:9", "--token-file", str(token), "--progress"]],
        "package.outdated": [["package", "outdated", "--project", str(work / "Fed"), "--from", str(package_feed), "--json"],
                             ["package", "outdated", "--project", str(work / "Fed"), "--from", str(package_feed), "--timeout", "30", "--json"]],
        "package.pack": [["package", "pack", str(pkg), "--out", str(archive), "--json"],
                         ["package", "publish", str(work / "tone-1.0.0.jagepackage"), str(archive), "--feed", str(work / "published"), "--json"],
                         ["package", "yank", "tone@1.0.0", "--feed", str(work / "published"), "--reason", "a fixture's yank", "--json"],
                         ["package", "yank", "tone@1.0.0", "--feed", str(work / "published"), "--undo", "--json"]],
        "package.search": [["package", "search", "--project", str(work / "Fed"), "--from", str(package_feed), "--from", str(vendor_feed), "--json"],
                           ["package", "search", "kit", "--all-engines", "--project", str(work / "Fed"), "--from", str(work / "published"), "--json"],
                           ["package", "search", "--timeout", "30", "--project", str(work / "Fed"), "--from", str(package_feed), "--json"]],
        "package.verify": [["package", "verify", str(archive), "--json"], ["package", "verify", str(changed), "--json"], ["package", "verify", str(pkg), "--json"],
                           ["package", "verify", "--project", str(project), "--json"]],
        "package.info": [["package", "info", str(archive), "--json"], ["package", "info", str(pkg), "--json"]],
        "package.info.name": [["package", "info", "tone@1.0.0", "--project", str(work / "Fed"), "--from", str(package_feed), "--json"],
                              ["package", "info", "kitpkg@1.0.0", "--project", str(work / "Fed"), "--from", str(work / "published"), "--json"],
                              ["package", "info", "tone@1.0.0", "--timeout", "30", "--project", str(work / "Fed"), "--from", str(package_feed), "--json"]],
        "package.cache": [["package", "cache", "list", "--json"], ["package", "cache", "remove", "tone", "--json"]],
        "export.install.progress": [["export", "install", EXPORT, "--from", str(feed), "--progress"]],
        "templates": [["project", "templates", "--json"]],
        "manual": [["manual", "list", "--json"]],
        "new.check": [["new", "Checked", "--folder", str(work / "Checked"), "--template", "game", "--check"],
                      ["new", "Fixture", "--folder", str(project), "--template", "empty", "--check"]],
        "module.plan": [["engine", "module", "plan", "android", "--json"]],
        "module.licence": [["engine", "module", "licence", "android", "--archives", str(archives), "--json"]],
        "module.install": [["engine", "module", "install", "android", "--archives", str(archives), "--accept-licence", accept, "--progress"]],
        "module.list": [["engine", "module", "list", "--json"], ["engine", "module", "list", "--project", str(project), "--json"]],
        "module.verify": [["engine", "module", "verify", "android", "--json"]],
        "module.prune": [["engine", "module", "prune", "--dry-run", "--json"], ["engine", "module", "prune", "--json"]],
        "module.remove": [["engine", "module", "remove", "android", "--part", "kit", "--json"]],
        "module.needs": [["engine", "module", "needs", "--json"]],
        # after module.remove took kit: tools lacks a part whose licence asks no acceptance, so its fix installs it
        "module.fix": [["engine", "module", "fix", "android", "--finding", "tools", "--archives", str(archives), "--progress"]],
        "devices": [["engine", "devices", "--sdk", str(sdk), "--json"], ["engine", "devices", "--sdk", str(sdk), "--project", str(project), "--device", "R5CX", "--json"]],
    }
    def clear_tone_store():
        tone_store = work / "store" / "tone"
        if not remove_tree(tone_store) or tone_store.exists():
            findings.append(f"fixture: could not remove read-only package store folder {tone_store} before package.restore")

    before = {("export.verify", 1): change_installed_file, ("package.verify", 1): change_archive_byte,
              ("package.restore", 0): clear_tone_store}
    # The shipped descriptors have no extra platforms. List one from a separate install to exercise the element type.
    sample = work / "sample"
    program = sample / "bin" / pathlib.Path(jage).name
    program.parent.mkdir(parents=True)
    shutil.copy2(jage, program)
    for dependency in pathlib.Path(jage).parent.iterdir():
        if dependency.is_file() and (dependency.suffix in (".dll", ".dylib") or ".so" in dependency.suffixes):
            shutil.copy2(dependency, program.parent / dependency.name)
    descriptor = sample / "share/jage/templates/portrait"
    descriptor.mkdir(parents=True)
    for file in ("template.json", "project.json"):
        shutil.copyfile(root / "engine/player/tests/fixtures/portrait" / file, descriptor / file)

    # element paths no engine output fills, each with the test that pins its type; an entry a line fills is a finding
    UNFILLED: dict[tuple[str, str], str] = {}
    if not answer["engine"]["modules"]:  # core.module_dirs fills them with an engine that holds a module
        UNFILLED = {("contract", "engine.modules[]" + m): "this engine holds no module" for m in ("", ".name", ".version", ".commit")}

    def add_fixture_feed():
        added = run("export", "feeds", "add", "fixture", str(feed), cwd=work, extra_env=home)
        if added.returncode != 0:
            findings.append(f"fixture: jage export feeds add exits {added.returncode}: {added.stdout.strip()[-400:]}")

    before[("doctor", 0)] = add_fixture_feed
    before[("module.prune", 0)] = unneeded_part
    for fid in [f for f in runs if f not in shapes]:
        findings.append(f"(a) cli/contract.py runs {fid}, which has no shape file")
    for fid in shapes:
        if fid not in runs:
            findings.append(f"(a) the feature {fid} has no run in cli/contract.py: add one against the fixture home and project")
    for fid, lines in runs.items():
        if fid not in shapes:
            continue
        members = shapes[fid][1]
        seen = set()
        for i, args in enumerate(lines):
            if (fid, i) in before:
                before[(fid, i)]()
            p = run(*args, cwd=work, extra_env=home)
            if p.returncode != 0:
                findings.append(f"(a) {fid}: jage {' '.join(args)} exits {p.returncode}: {p.stdout.strip()[-400:]}")
                continue
            if not members:
                continue
            if "--progress" in args:
                check_records(fid, args, p.stdout)
            text = last_line(p.stdout) if "--progress" in args else p.stdout
            try:
                output = json.loads(text)
            except json.JSONDecodeError as e:
                findings.append(f"(a) {fid}: jage {' '.join(args)} prints no JSON value ({e}): {p.stdout.strip()[:200]}")
                continue
            check_output(fid, members, output, seen)
        if fid == "templates":
            listed = run("project", "templates", "--json", cwd=work, extra_env=home, binary=program)
            if listed.returncode != 0:
                findings.append(f"(a) templates: listing the sample install exits {listed.returncode}")
            else:
                check_output(fid, members, json.loads(listed.stdout), seen)
        for path in members:
            if path not in seen and (fid, path) not in UNFILLED:
                findings.append(f"(a) {fid}: no command line gives {path} a value: add a line whose output fills it")
            if path in seen and (fid, path) in UNFILLED:
                findings.append(f"(a) {fid}: a command line fills {path}: remove its UNFILLED entry")
    # a refusal's sentence is the last line of stdout that is not empty
    refused = run("new", "2 fast", "--folder", str(work / "Refused"), cwd=work, extra_env=home)
    if refused.returncode != 1 or not last_line(refused.stdout):
        findings.append(f"(a) new: a refused name exits {refused.returncode} with the last stdout line {last_line(refused.stdout)!r}: a refusal exits 1 with its sentence there")
    refused_progress = run("new", "2 fast", "--folder", str(work / "RefusedProgress"), "--progress", cwd=work, extra_env=home)
    try:
        refused_rec = json.loads(last_line(refused_progress.stdout))
    except json.JSONDecodeError:
        refused_rec = {}
    if refused_progress.returncode != 1 or refused_rec.get("ok") is not False or not refused_rec.get("error") or (work / "RefusedProgress").exists():
        findings.append(f"(a) new.progress: a refused name exits {refused_progress.returncode} with {refused_progress.stdout.strip()[:200]!r}: a refusal exits 1 with an error record")
    if (work / "Checked").exists():
        findings.append("(a) new.check: jage new --check wrote the folder it checked: the check writes nothing")
    # a module install without the acceptance of its licence is a refusal and writes nothing
    refused = run("engine", "module", "install", "android", "--archives", str(archives), "--json", cwd=work, extra_env=dict(home, JAGE_EXPORT_HOME=str(work / "home-without")))
    if refused.returncode != 1 or "--accept-licence fixture-licence=" not in last_line(refused.stdout) or (work / "home-without" / "tools" / "fx").exists():
        findings.append(f"(a) module.install: an install without --accept-licence exits {refused.returncode} with the last stdout line {last_line(refused.stdout)!r}: it refuses and installs nothing")
    # no adb in the home, the environment or an option: the module's fix
    refused = run("engine", "devices", "--json", cwd=work, extra_env=home)
    if refused.returncode != 1 or "jage engine module install android --part platform-tools" not in last_line(refused.stdout):
        findings.append(f"(a) devices: a list without an adb exits {refused.returncode} with the last stdout line {last_line(refused.stdout)!r}: a refusal exits 1 naming the module")
    # with every part in place again, the tools finding of the fixture's stand-in parts has no fix jage runs
    refused = run("engine", "module", "fix", "android", "--finding", "tools", "--json", cwd=work, extra_env=home)
    if refused.returncode != 1 or "has no fix jage runs" not in last_line(refused.stdout):
        findings.append(f"(a) module.fix: a finding without a runnable fix exits {refused.returncode} with the last stdout line {last_line(refused.stdout)!r}: a refusal exits 1 with its sentence there")
    refused = run("doctor", "--fix", "exports.no-such-platform", "--json", cwd=work, extra_env=home)
    if refused.returncode != 1 or not last_line(refused.stdout) or last_line(refused.stdout).startswith("{"):
        findings.append(f"(a) doctor: a fix of no finding exits {refused.returncode} with the last stdout line {last_line(refused.stdout)!r}: a refusal exits 1 with its sentence there")

for f in findings:
    print(f"cli.contract: {f}")
print(f"cli.contract: contract {major}.{minor}, {len(shapes)} features, {len(minors)} history entries, {len(findings)} findings")
sys.exit(1 if findings else 0)
