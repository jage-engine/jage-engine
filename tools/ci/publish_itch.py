"""cli.publish_itch drives the CLI and MCP with signed layouts and a local stand-in only."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import zipfile

from test_temp import temp_dir

jage, standin = (Path(arg).resolve() for arg in sys.argv[1:])
target = "studio/sample"
channels = ["windows", "mac", "linux", "android", "web"]
failures = []


def check(ok, label):
    print(("PASS " if ok else "FAIL ") + label)
    if not ok:
        failures.append(label)


def layout(folder, platform, filename="player.bin", version="1.0.0", release=False):
    folder.mkdir(parents=True, exist_ok=True)
    data = b"game"
    (folder / filename).write_bytes(data)
    empty = hashlib.sha256(b"").hexdigest()
    identity = dict(build="a" * 64, platform=platform, version=version, runtime=empty, code=empty, content=empty)
    entry = {"path": filename, "hash": hashlib.sha256(data).hexdigest(), "class": "data", "size": len(data)}
    manifest = dict(format="jage-build", version=2, identity=identity, files=[entry], packs=[], signing="release" if release else "development")
    (folder / "manifest.json").write_bytes(json.dumps(manifest).encode())
    return subprocess.check_output([standin, "release" if release else "sign"], cwd=folder, env=clean, text=True).strip()


def publish(*options, key=True, fault="", mcp=False, game=target):
    if log.exists():
        log.unlink()
    (root / "fault").write_text(fault, encoding="utf-8")
    env = clean.copy()
    if key:
        env["BUTLER_API_KEY"] = "fixture-only-canary"
    args = ["itch", "--target", game, "--archives", "archives", *options]
    cmd = ["publish", *args]
    request = None
    if mcp:
        cmd = ["mcp", "--allow", str(root)]
        params = {"name": "cli.publish", "arguments": {"args": " ".join(args)}}
        request = "".join(json.dumps(dict(jsonrpc="2.0", id=i, method=method, params=p)) + "\n"
                          for i, method, p in [(1, "initialize", {}), (2, "tools/call", params)])
    result = subprocess.run([jage, *cmd], cwd=root, env=env, input=request, capture_output=True, text=True, timeout=30)
    recorded = log.read_text(encoding="utf-8") if log.exists() else ""
    if "fixture-only-canary" in result.stdout + result.stderr + recorded or "private-tool-output" in result.stdout + result.stderr:
        raise AssertionError("publisher exposed private data")
    calls = [json.loads(line) for line in recorded.splitlines()]
    return result.returncode, result.stdout, calls


with temp_dir("publish-itch") as scratch:
    # the tool lies outside the folder an MCP call may write, which starts no program from there
    root, home = scratch / "game", scratch / "home"
    root.mkdir()
    folder = home / "tools/itch/butler"
    log = root / "calls"
    pins = root / "pins.json"
    clean = dict(os.environ, JAGE_EXPORT_HOME=str(home), JAGE_TOOL_PINS=str(pins), JAGE_BATCH="1",
                 PATH=str(folder))
    clean.pop("BUTLER_API_KEY", None)
    archive = root / "archives/fake.zip"
    archive.parent.mkdir()
    tool = "butler" + standin.suffix
    with zipfile.ZipFile(archive, "w") as z:
        binary = zipfile.ZipInfo("host/" + tool)
        binary.external_attr = 0o100644 << 16
        z.writestr(binary, standin.read_bytes())
    data = archive.read_bytes()
    pin = dict(file=archive.name, format="zip", strip=1, size=len(data), sha256=hashlib.sha256(data).hexdigest(), tools=[tool])
    part = dict(id="butler", version="15.32.0", folder="itch/butler", archives=[pin])
    pins.write_text(json.dumps(dict(format="jage-tool-pins", version=1, modules=[dict(platform="itch", parts=[part])])), encoding="utf-8")
    builds = root / "builds"
    layout(builds / "windows", "windows", version="1.0")
    rc, out, calls = publish("--channel", "preview", "--dry-run", "--json", key=False)
    check(rc == 0 and not calls and "studio/sample:preview --userversion 1.0" in json.loads(out)["channels"][0]["command"],
          "custom channel previews the default game version without credentials")
    check(rc == 0 and len(json.loads(out)["warnings"]) == 1 and "--release" in json.loads(out)["warnings"][0], "a build signed with the development key is named with --release")
    layout(builds / "windows", "windows")
    layout(builds / "macos/Sample Game.app/Contents/Resources", "macos")
    rc, out, calls = publish("--channel", "windows", "--channel", "linux")
    check(rc == 1 and "builds/linux" in out and not calls, "missing second channel prevents every push")
    rc, out, calls = publish("--channel", "mac", key=False)
    check(rc == 1 and "BUTLER_API_KEY" in out and not calls, "missing environment variable")
    rc, out, calls = publish(game="studio/sample:other")
    check(rc == 2 and "--target" in out and not calls, "target cannot supply another channel")
    layout(builds / "linux", "linux")
    layout(builds / "web", "web", "index.html")
    android = builds / "android"
    android.mkdir()

    def package_apk(release=False):
        layout(root / "assets", "android", release=release)
        with zipfile.ZipFile(android / "Sample.apk", "w") as apk:
            for path in (root / "assets").iterdir():
                apk.write(path, "assets/" + path.name)

    package_apk()
    (android / "debug.keystore").write_bytes(b"fixture")
    rc, out, calls = publish("--dry-run")
    check(rc == 0 and not calls and not folder.exists() and out.count("butler push ") == 5 and
          all(f"{target}:{c} --userversion 1.0.0" in out for c in channels) and "redacted" in out, "dry run lists all commands without installing or starting butler")
    index = builds / "web/index.html"
    index.unlink()
    rc, out, calls = publish("--dry-run")
    check(rc == 1 and "index.html" in out and not calls, "web requires index.html")
    index.write_bytes(b"edit")
    rc, out, calls = publish()
    check(rc == 1 and "index.html" in out and not calls, "changed last build blocks the first push")
    index.write_bytes(b"game")
    signature = builds / "linux/manifest.sig"
    signed = signature.read_bytes()
    signature.write_bytes(b"bad")
    rc, out, calls = publish("--dry-run", "--json")
    check(rc == 1 and "manifest" in out and not calls, "dry run verifies the signature")
    signature.write_bytes(signed)
    layout(builds / "linux", "windows")
    rc, out, calls = publish("--channel", "linux")
    check(rc == 1 and "platform" in out and not calls, "wrong signed platform rejected")
    layout(builds / "linux", "linux")
    rc, out, calls = publish("--channel", "windows", mcp=True)
    check(rc == 0 and "installs no tool" in out and not calls and not folder.exists(), "MCP names the missing butler and installs none")
    archive.write_bytes(bytes(len(data)))
    rc, out, calls = publish()
    check(rc == 1 and "SHA-256" in out and not calls, "wrong tool hash refused")
    archive.write_bytes(data)
    rc, out, calls = publish("--version", "2.3.4", "--json")
    pushes = [call["args"] for call in calls[:-1]]
    check(rc == 0 and len(pushes) == 5 and all(a[0] == "push" and a[2:] == [target + ":" + c, "--userversion", "2.3.4", "--ignore", ".jage-build*"]
          for a, c in zip(pushes, channels)) and all(call["env"] for call in calls), "five channel arguments, user version and environment only")
    check(len(calls) == 6 and calls[3]["files"] == ["Sample.apk"], "only the verified APK leaves the Android build")
    check(rc == 0 and calls and calls[-1]["args"] == ["status", target, "--json"] and
          [c["build_id"] for c in json.loads(out)["channels"]] == [42, 43, 44, 45, 46], "status prefers a positive pending id and falls back to head")
    archive.unlink()
    rc, out, calls = publish("--channel", "windows=preview", mcp=True)
    check(rc == 0 and len(calls) == 2 and calls[0]["args"][2:] == [target + ":preview", "--userversion", "1.0.0", "--ignore", ".jage-build*"]
          and "47" in out and '"exit_code\\":0' in out.replace(" ", ""), "MCP publishes one custom channel from the cached tool")
    for mode, step in [("push", "push"), ("status", "status"), ("malformed", "status")]:
        rc, out, calls = publish("--channel", "windows", "--json", fault=mode)
        check(rc == 1 and step in out and len(calls) == (1 if mode == "push" else 2), mode + " failure without tool output")
        if mode == "push":
            check("authentication" in out, "publisher reports the authentication failure without echoing credentials")

    public_key = layout(builds / "windows", "windows", release=True)
    package_apk(release=True)
    for channel in ("windows", "android"):
        rc, out, calls = publish("--channel", channel, "--dry-run", key=False)
        check(rc == 1 and "manifest" in out and not calls, channel + " rejects an untrusted release")
        rc, out, calls = publish("--channel", channel, "--key", public_key, "--dry-run", key=False)
        check(rc == 0 and not calls and target + ":" + channel in out and public_key not in out,
              channel + " previews a release signed by the specified key")
        check("development key" not in out, channel + " signed for release has no warning")
    rc, out, calls = publish("--channel", "windows", "--key", public_key, mcp=True)
    check(rc == 0 and len(calls) == 2 and "42" in out and public_key not in json.dumps(calls),
          "MCP verifies with the game's key and keeps it out of the publisher arguments")
    rc, out, calls = publish("--key", public_key, "--key", public_key, "--dry-run")
    check(rc == 2 and "repeated" in out and not calls, "reject a repeated manifest key")

sys.exit(bool(failures))
