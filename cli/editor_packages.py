"""One editor package, two projects and one pinned bake command (manual 28)."""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402
from editor_terminal import answer  # noqa: E402

jage, host, runtime = sys.argv[1:4]
tools = """
using Jage.Editor;
using Jage.UI;
using System.IO;
using System.Buffers.Binary;

[EditorExtension("Beds")]
public sealed class Beds : EditorExtension
{
    public override void Start(EditorContext context) => File.AppendAllText(Path.Combine(context.ProjectFolder, "starts"), "x");
}

[InspectorSection(typeof(Jage.Components.Transform))]
public sealed class Soil : InspectorSection
{
    public override void Build(InspectorBuilder inspector) => inspector.Info(v => "Planting position");
}

[EditorPanel("bed.view", "Plant beds")]
public sealed class BedsPanel : EditorPanel
{
    public override void Build(Element root) => root.Add(new Label("Seedlings"));

    [EditorCommand("bed.add", "Add bed")]
    public static void Add(EditorContext context) => context.Apply(SceneEdit.Create("Bed"));

    [BakeStep("bed.count", Inputs = new[] { "plants.txt" }, Outputs = new[] { "plants.bin" })]
    public static void Count(BakeContext context)
    {
        byte[] result = new byte[4];
        BinaryPrimitives.WriteInt32LittleEndian(result, context.Read("plants.txt").Length);
        context.Write("plants.bin", result);
    }
}
"""


def invoke(*args, refusal="", lines=""):
    p = subprocess.run([jage, *args], input=lines, cwd=root, env=env, encoding="utf-8", errors="replace", capture_output=True, timeout=300)
    text = p.stdout + p.stderr
    if refusal:
        assert p.returncode and refusal in text, (args, refusal, text[-2500:])
        return text
    assert p.returncode == 0, (args, text[-2500:])
    return p.stdout


def require(version, below=None):
    data = json.loads(project.read_text(encoding="utf-8"))
    need = dict(name="beds", version=version, purpose="Place plant beds")
    if below:
        need["below"] = below
    data["settings"]["editor_extensions"] = [need]
    project.write_text(json.dumps(data), encoding="utf-8")


def doctor():
    result = json.loads(invoke("doctor", "--offline", "--project", game, "--json"))
    return next(row for row in result["findings"] if row["id"] == "project.extensions")


with temp_dir("editor-packages") as work:
    root = Path(work).resolve()
    env = dict(os.environ, JAGE_BATCH="1", JAGE_EXPORT_HOME=str(root / "home"), JAGE_USER_DATA_DIR=str(root / "data"))
    author, game, second, feed = (root / name for name in ("Author", "Garden", "Field", "feed"))
    for folder in (author, game, second):
        invoke("new", folder.name, "--folder", folder)
    (author / "editor").mkdir(exist_ok=True)
    file = author / "editor" / "Beds.cs"
    file.write_text(tools, encoding="utf-8")
    assembly = json.loads(invoke("script", "build", author, "--editor"))["editor"]
    package = ["name=beds", "version=1.2.0"]
    pack = ["edit", "extension.pack", *package, "assembly=" + assembly, "feed=" + str(feed)]
    fingerprint = json.loads(invoke("edit", "extension.keygen", "author=Garden Tools"))["fingerprint"]
    assert len(fingerprint) == 64
    native = root / "native.jageexport"
    classes = dict(item.split("=", 1) for item in sys.argv[4:])
    env.pop("JAGE_EXPORT_SIGNING_KEY", None)
    if not any(classes.values()):
        invoke(*pack[:-1], "out=" + str(native))
        development = invoke("edit", "extension.install", *package, "archive=" + str(native))
        assert "development key" in development, development
        invoke("edit", "extension.remove", "name=beds")
    else:
        for access, configured in classes.items():
            dest = root / (access + ".jageexport")
            if configured:
                invoke(*pack[:-1], "out=" + str(dest), "class=" + access, refusal="extension.keygen")
            else:
                invoke(*pack[:-1], "out=" + str(dest), "class=" + access)
                invoke("edit", "extension.install", *package, "archive=" + str(dest), refusal="release or author key")
    pack.append("key=" + fingerprint)
    archive = Path(json.loads(invoke(*pack))["file"])
    other = root / "extra.dll"
    other.write_bytes(Path(assembly).read_bytes().replace(b"System.Runtime\0", b"System.Unknown\0"))
    invoke(*pack[:4], "assembly=" + str(other), "out=" + str(root / "bad.jageexport"), pack[-1], refusal="references System.Unknown")
    (author / "source" / "GameOnly.cs").write_text("public class GameOnly { }", encoding="utf-8")
    file.write_text(tools + "public class Depends : GameOnly { }", encoding="utf-8")
    invoke("script", "build", author, "--editor")
    invoke(*pack, refusal="references Author")
    broken = root / archive.name
    with zipfile.ZipFile(archive) as source, zipfile.ZipFile(broken, "w") as target:
        for info in source.infolist():
            content = source.read(info.filename)
            if info.filename == "tools.dll":
                content = bytes([content[0] ^ 1]) + content[1:]
            target.writestr(info, content)
    install = ["edit", "extension.install", *package]
    invoke(*install, "archive=" + str(broken), refusal="manifest")
    project = game / "project.json"
    require("1.2.0")
    assert "extension.install name=beds version=1.2.0" in doctor()["fix"]
    for args in (["edit", "list", "--project", game], ["mcp", "--project", game], ["editor", game, "--headless", "--frames", "1"]):
        missing = invoke(*args, refusal="Place plant beds")
        assert "extension.install name=beds version=1.2.0" in missing, missing
    invoke("export", "feeds", "add", "plants", feed)
    permission = ["edit", "extension.trust", "--project", second]
    invoke(*permission, refusal="interactive terminal", lines="yes\n")
    if os.name == "posix":
        answer([jage, *permission], root, env, "editor folder")
        assert json.loads(invoke("edit", "extension.list", "--project", second))["allowed"]
    assert "Garden Tools" in invoke(*install, refusal=fingerprint)
    assert not list((root / "home").rglob("feeds-seen.json"))
    request = dict(jsonrpc="2.0", id=1, method="tools/call",
                   params=dict(name="extension.install", arguments=dict(name="beds", version="1.2.0", archive=str(archive))))
    refused = invoke("mcp", "--project", second, "--allow", root / "home", "--allow-read", feed, lines=json.dumps(request) + "\n")
    assert '"isError":true' in refused, refused
    assert not json.loads(invoke("edit", "extension.keys"))["authors"]
    if os.name == "posix":
        answer([jage, *install], root, env, "Garden Tools", fingerprint, reply="no")
        assert not json.loads(invoke("edit", "extension.keys"))["authors"]
        answer([jage, *install], root, env, "Garden Tools", fingerprint)
        assert fingerprint in invoke("edit", "extension.keys")
        invoke("edit", "extension.forget", "fingerprint=" + fingerprint)
        assert fingerprint in doctor()["summary"]
        answer([jage, *install, "archive=" + str(archive)], root, env, "Garden Tools", fingerprint)
    else:
        author_key = json.loads(invoke("edit", "extension.keygen", "author=Garden Tools"))
        assert author_key["fingerprint"] != fingerprint
        if not native.exists():
            sys.exit(0)
        install.append("archive=" + str(native))
    invoke(*install, "--project", second)
    assert not (second / "starts").exists()
    assert doctor()["severity"] == "ok"
    installed = next((root / "home").rglob("tools.dll"))
    installed.write_bytes(b"damaged")
    assert "signed manifest" in doctor()["summary"]
    invoke("edit", "list", "--project", game, refusal="signed manifest")
    invoke(*install)
    assert doctor()["severity"] == "ok"
    require("1.3.0")
    invoke("edit", "list", "--project", game, refusal="installed 1.2.0")
    require("1.1.0", "2.0.0")
    for folder in (game, second):
        assert not (folder / "starts").exists()
        edit = ["--project", folder]
        assert "bed.add" not in invoke("edit", "list", *edit, "--no-extensions")
        assert not (folder / "starts").exists()
        listing = json.loads(invoke("edit", "extension.list", *edit, "--trust-extensions"))
        assert listing["units"][0]["scope"] == "editor" and listing["units"][0]["loaded"], listing
        assert (folder / "starts").read_text() == "x"
        assert not list(folder.rglob("tools.dll"))
        assert not json.loads(invoke("edit", "extension.list", *edit))["allowed"]
        scene = [*edit, "--trust-extensions", "--scene", "main"]
        assert "Seedlings" in invoke("edit", "panel.read", *scene, "panel=bed.view")
        assert json.loads(invoke("edit", "bed.add", *scene))["edits"] == 1
        entity = json.loads(invoke("edit", "entity.create", *scene, "name=Planter"))["created"]
        read = ["edit", "inspector.read", *scene, "entity=" + entity]
        if "Transform" not in invoke(*read):
            invoke("edit", "component.add", *scene, "id=" + entity, "type=Transform")
        view = invoke(*read)
        assert "Planting position" in view, view[:1500]
    if os.name == "posix":
        answer([jage, *permission], root, env, "beds 1.2.0")
        assert json.loads(invoke("edit", "extension.list", "--project", second))["allowed"]
        answer([jage, *permission, "allow=false"], root, env, "Turn off")
        assert not json.loads(invoke("edit", "extension.list", "--project", second))["allowed"]
    (game / "plants.txt").write_bytes(b"mint")
    data = json.loads(project.read_text(encoding="utf-8"))
    build = ["build", game, "--server", "--platform", host, "--out", root / "out", "--trust-extensions", "--verify-bake"]
    data["settings"]["build"]["bake_steps"] = ["beds/1.3.0:bed.count"]
    project.write_text(json.dumps(data), encoding="utf-8")
    invoke(*build, refusal="beds/1.3.0")
    data["settings"]["build"]["bake_steps"] = ["beds/1.2.0:bed.count"]
    project.write_text(json.dumps(data), encoding="utf-8")
    starts = game / "starts"
    before = starts.read_bytes()
    invoke(*build)
    assert next((root / "out").rglob("plants.bin")).read_bytes() == struct.pack("<I", 4)
    commit = json.loads(invoke("contract", "--json"))["engine"]["commit"]
    prefix = hashlib.sha256((commit + "\n" + runtime).encode()).hexdigest()[:16] + "-"
    assert list((game / "cache/build/bake").glob(prefix + "*.bake"))
    assert starts.read_bytes() == before and not list((root / "out").rglob("tools.dll"))
    (game / "editor").mkdir(exist_ok=True)
    local = game / "editor" / "Local.cs"
    local.write_text('using Jage.Editor; public class Local { [EditorCommand("bed.add")] public static void Clash(EditorContext c) {} }', encoding="utf-8")
    invoke("script", "build", game, "--editor")
    clash = invoke("edit", "extension.list", "--project", game, "--trust-extensions")
    assert "both beds and editor/" in clash, clash[:1500]
    local.write_text(local.read_text().replace("bed.add", "local.add"), encoding="utf-8")
    calls = [("extension.list", {}), ("script.schemas", {"compile": True}), ("extension.list", {}), ("extension.remove", {"name": "beds"}), ("extension.list", {})]
    requests = [json.dumps({"jsonrpc": "2.0", "id": i, "method": "tools/call", "params": {"name": name, "arguments": args}}) for i, (name, args) in enumerate(calls)]
    replies = invoke("mcp", "--project", game, "--trust-extensions", "--allow", root / "home", lines="\n".join(requests) + "\n")
    answers = [json.loads(row) for row in replies.splitlines() if "id" in json.loads(row)]
    assert len(answers) == len(calls) and all(not row["result"].get("isError") for row in answers), replies[-3000:]
    a, b, c = [json.loads(answers[i]["result"]["content"][0]["text"]) for i in (0, 2, 4)]
    for listing in (a, b, c):
        assert str(root / "home") not in str(listing) and all("path" not in unit for unit in listing["units"]), listing
    assert a["units"][0]["unit"] == b["units"][0]["unit"] and "local.add" in str(b), b
    assert not c["units"][0]["loaded"] and c["units"][0]["collected"] and "bed.add" not in str(c["extensions"]), c
    invoke(*build, refusal="beds/1.2.0")
    data["settings"]["build"].pop("bake_steps")
    project.write_text(json.dumps(data), encoding="utf-8")
    invoke(*build)
    assert not list((root / "out").rglob("plants.bin"))
    assert not list((root / "out").rglob("tools.dll"))
