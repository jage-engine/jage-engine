"""cli.start_twins: the engine's commands of a launcher's path, walked through `jage mcp` tools (manual 01, "cli.start_twins").

Usage: start_twins.py <twin jage> <jage> <jage_test_standin_engine> <jage_standin_adb>. The twin jage is the engine's jage with the test
platform twin (cli/start_twins/twin_platform.cpp): an exporter whose Build & Run is a launcher that echoes, two devices and a module whose
parts the test's pins file names on a loopback http server. One `twin mcp` session walks: an engine installed from a stand-in folder feed and
used, the project commands, the module's plan, licence and install, the devices of twin and of Android through the stand-in adb, the twin's
export package, Build & Run, the tour and the manual. The editor starts as a launcher would start it: `jage editor` with
--created-from and --started-at writes `start: create`, and --play of the new project writes `start: play-first` after its compile.
"""
import hashlib
import http.server
import io
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tarfile
import threading
import time
import zipfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

root = pathlib.Path(__file__).resolve().parents[1]
twin, jage, standin_engine, standin_adb = (os.path.abspath(a) for a in sys.argv[1:5])
findings = []
exe = ".exe" if os.name == "nt" else ""


def check(ok, what):
    if not ok:
        findings.append(what)
    return ok


class Mcp:
    """One `twin mcp` session: tools/call by name; the session's standard output holds its answers and nothing else."""

    def __init__(self, env, cwd):
        self.proc = subprocess.Popen([twin, "mcp", "--allow", str(cwd)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=cwd, env=env,
                                     text=True, encoding="utf-8", errors="replace", bufsize=1)
        self.next_id = 0
        self.errors = []
        threading.Thread(target=lambda: self.errors.extend(self.proc.stderr), daemon=True).start()
        self.request("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "cli.start_twins", "version": "1"}})

    def request(self, method, params):
        self.next_id += 1
        self.proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.next_id, "method": method, "params": params}) + "\n")
        self.proc.stdin.flush()
        while True:
            line = self.proc.stdout.readline()
            if not line:
                raise RuntimeError(f"jage mcp ended during {method}: {''.join(self.errors[-20:])}")
            try:
                message = json.loads(line)
            except json.JSONDecodeError:
                message = None
            if not (isinstance(message, dict) and message.get("jsonrpc") == "2.0"):
                raise RuntimeError(f"jage mcp wrote a line that is no answer during {method}: {line.rstrip()[:200]}")
            if message.get("id") == self.next_id:
                return message

    def tool(self, name, arguments):
        """(is_error, the texts of the result)"""
        result = self.request("tools/call", {"name": name, "arguments": arguments}).get("result", {})
        return bool(result.get("isError")), [c.get("text", "") for c in result.get("content", [])]

    def cli(self, command, args):
        """a cli.* tool: its exit code, the JSON objects it printed, the last one last, and its lines with its diagnostics; a path in args is quoted, the tool splits on spaces"""
        _, texts = self.tool("cli." + command, {"args": args})
        try:
            answer = json.loads(texts[0]) if texts else {}
        except json.JSONDecodeError:  # a refusal is a sentence
            answer = {"diagnostics": texts[0]}
        code, text = answer.get("exit_code"), answer.get("output", "")
        printed = text.splitlines() + answer.get("diagnostics", "").splitlines()
        objects, at, decoder = [], 0, json.JSONDecoder()
        # each object the command printed, one line or pretty-printed over several
        while (at := text.find("{", at)) >= 0:
            try:
                value, end = decoder.raw_decode(text, at)
            except json.JSONDecodeError:
                at += 1
                continue
            objects.append(value)
            at = end
        return code, objects, printed

    def editor(self, name, arguments):
        """an editor tool: (ok, its value or its sentence)"""
        is_error, texts = self.tool(name, arguments)
        if is_error:
            return False, texts[0] if texts else ""
        return True, json.loads(texts[0]) if texts and texts[0].strip().startswith(("{", "[")) else (texts[0] if texts else "")

    def close(self):
        self.proc.stdin.close()
        try:
            self.proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            self.proc.kill()


class Files(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


def write_lf(path, text):
    """a fixture file with LF line ends on every system: Windows text mode would write CRLF, and the engine reads the bytes"""
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def run(program, *args, cwd, env, timeout=900):
    return subprocess.run([program, *args], capture_output=True, text=True, encoding="utf-8", errors="replace", cwd=cwd, env=env, timeout=timeout)


answer = json.loads(run(twin, "contract", "--json", cwd=root, env=dict(os.environ, JAGE_BATCH="1")).stdout)
commit = answer["engine"]["commit"]

with temp_dir("cli-start-twins") as work, temp_dir("cli-start-twins-sdk") as sdk:
    work, sdk = pathlib.Path(work), pathlib.Path(sdk)
    home, served, feed = work / "home", work / "served", work / "feed"
    served.mkdir()
    env = dict(os.environ, JAGE_BATCH="1", JAGE_EXPORT_HOME=str(home), JAGE_TOOL_PINS=str(work / "tool-pins.json"), JAGE_EDITOR_STATE=str(work / "editor-state.json"),
               ANDROID_HOME="", JAGE_STANDIN_ADB_TRANSCRIPT=str(root / "tools" / "android" / "adb_transcript.json"),
               JAGE_STANDIN_ADB_SCENARIO="devices", JAGE_STANDIN_ADB_CALLS=str(work / "adb-calls.txt"), JAGE_TEST_ADB=str(standin_adb))

    # the twin module's parts: two small archives and a licence manifest on a loopback http server of the test
    licence_text = "Twin terms: accept them for yourself.\n"
    write_lf(served / "repository.xml", '<?xml version="1.0"?>\n<sdk:repository xmlns:sdk="http://example.invalid/sdk"><license id="twin-licence" type="text">'
             + licence_text + "</license></sdk:repository>\n")
    with zipfile.ZipFile(served / "twin-tool-1.0.zip", "w") as z:
        z.writestr("pkg/source.properties", "Pkg.Revision=1.0\n")
        z.writestr("pkg/bin/twin-run", "#!/bin/sh\n")
    with tarfile.open(served / "twin-kit-2.1.tar.gz", "w:gz") as t:
        for name, text in (("kit/release", 'KIT_VERSION="2.1"\n'), ("kit/bin/kit", "kit stand-in\n")):
            data = text.encode()
            info = tarfile.TarInfo(name)
            info.size = len(data)
            t.addfile(info, io.BytesIO(data))
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), lambda *a: Files(*a, directory=str(served)))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{server.server_address[1]}"

    def pinned(file, fmt, tool):
        data = (served / file).read_bytes()
        return {"host": "", "url": f"{base}/{file}", "file": file, "sha256": hashlib.sha256(data).hexdigest(), "size": len(data), "unpacked": 64, "format": fmt, "strip": 1,
                "home_subpath": "", "tools": [tool]}
    parts = [{"id": "tool", "title": "Twin tool", "version": "1.0", "licence": "twin-licence", "folder": "twin/tool/1.0", "archives": [pinned("twin-tool-1.0.zip", "zip", "bin/twin-run")],
              "version_keys": [{"file": "source.properties", "key": "Pkg.Revision", "value": "1.0"}]},
             {"id": "kit", "title": "Twin kit", "version": "2.1", "licence": "twin-free", "folder": "twin/kit-2.1", "archives": [pinned("twin-kit-2.1.tar.gz", "tar.gz", "bin/kit")],
              "version_keys": [{"file": "release", "key": "KIT_VERSION", "value": "2.1"}]}]
    licences = [{"id": "twin-licence", "title": "Twin licence", "terms_url": "https://example.invalid/terms", "accept": True},
                {"id": "twin-free", "title": "Twin free licence", "terms_url": "https://example.invalid/free", "accept": False}]
    write_lf(work / "tool-pins.json", json.dumps({"format": "jage-tool-pins", "version": 1, "modules": [
        {"platform": "twin", "licence_source": f"{base}/repository.xml", "licences": licences, "parts": parts}]}))

    # a stand-in engine's install folder packed into a folder feed, as the night's package job publishes an engine
    install = work / "standin-install"
    standin_commit = "a1b2c3d4e5f6"
    (install / "bin").mkdir(parents=True)
    shutil.copy2(standin_engine, install / "bin" / ("jage" + exe))
    for rel, text in (("share/jage/engine.json", json.dumps({"format": "jage-engine", "version": answer["engine"]["version"].split("+")[0], "commit": standin_commit,
                                                              "platform": answer["engine"]["system"].split("-")[0], "system": answer["engine"]["system"], "profile": "editor"}) + "\n"),
                      ("share/jage/standin.cfg", f"commit={standin_commit}\n"), ("share/jage/templates/game/project.json", '{"name": "Game"}\n'),
                      ("player/runtime/runtime.json", json.dumps({"platform": answer["engine"]["system"].split("-")[0], "commit": standin_commit, "graphics": "metal"}) + "\n"),
                      ("dotnet/dotnet", "d" * 4000), ("dotnet/sdk/10.0.401/.version", "10.0.401\n")):
        (install / rel).parent.mkdir(parents=True, exist_ok=True)
        write_lf(install / rel, text)
    packed = run(twin, "engine", "pack", "--root", str(install), "--feed", str(feed), cwd=work, env=env)
    check(packed.returncode == 0, f"fixture: jage engine pack exits {packed.returncode}: {(packed.stdout + packed.stderr).strip()[-400:]}")
    # the twin's export package: a runtime of the platform twin from this engine, in a folder feed of its own
    runtime, export_feed = work / "twin-runtime", work / "export-feed"
    runtime.mkdir()
    write_lf(runtime / "runtime.json", json.dumps({"platform": "twin", "commit": commit, "graphics": "none"}) + "\n")
    write_lf(runtime / "jage-player", "twin player")
    write_lf(runtime / "runtime-notices.json", json.dumps({"version": 1, "platform": "twin", "entries": [{"name": "Twin runtime", "feature": "", "text": "The twin runtime of cli.start_twins."}]}) + "\n")
    packed = run(twin, "export", "pack", "--runtime", str(runtime), "--feed", str(export_feed), cwd=work, env=env)
    check(packed.returncode == 0, f"fixture: jage export pack of twin exits {packed.returncode}: {(packed.stdout + packed.stderr).strip()[-400:]}")
    # an SDK folder whose adb is the stand-in replaying the scenario devices, outside the folders a call may write, where no tool starts
    (sdk / "platform-tools").mkdir(parents=True)
    shutil.copy2(standin_adb, sdk / "platform-tools" / ("adb" + exe))

    mcp = Mcp(dict(env, ANDROID_HOME=str(sdk)), work)  # an MCP caller names no SDK folder: the server's starter sets it
    try:
        # 2. Engines: install from the folder feed, list, use
        code, out, printed = mcp.cli("engine", f'install --from "{feed}" --json')
        check(code == 0 and out and out[-1].get("commit") == standin_commit, f"cli.engine install --from <feed>: exit {code}, {printed[-3:]}")
        code, out, printed = mcp.cli("engine", "list --json")
        listed = out[-1].get("engines", []) if out else []
        check(code == 0 and any(e.get("commit") == standin_commit for e in listed), f"cli.engine list --json: exit {code}, {printed[-3:]}")
        code, out, printed = mcp.cli("engine", f"use {standin_commit} --json")
        selected = home / "current" / "selected"
        named = selected.read_text(encoding="utf-8") if selected.is_file() else None
        check(code == 0 and named == f"{standin_commit}/engine\n", f"cli.engine use: exit {code}, {printed[-3:]}, selection {named!r}")

        # the feed's engine is its core; a part named by hand comes from the same feed, goes and is offered again with its size
        def parts():
            code, out, printed = mcp.cli("engine", f"part list --commit {standin_commit} --json")
            check(code == 0 and out, f"cli.engine part list --json: exit {code}, {printed[-3:]}")
            return {p["name"]: p for p in (out[-1].get("parts", []) if out else [])}
        engine_folder = home / standin_commit / "engine"
        have = parts()
        check(set(have) == {"dotnet", "player"} and not any(p["installed"] for p in have.values()) and all(p["download"] > 0 for p in have.values()), f"the core's parts: {have}")
        check(not (engine_folder / "dotnet").exists() and not (engine_folder / "player").exists(), "the installed core holds a part's folder")
        code, out, printed = mcp.cli("engine", f"part install dotnet --commit {standin_commit} --json")
        check(code == 0 and (engine_folder / "dotnet" / "sdk" / "10.0.401" / ".version").is_file() and parts()["dotnet"]["installed"], f"cli.engine part install: exit {code}, {printed[-3:]}")
        code, out, printed = mcp.cli("engine", f"part remove dotnet --commit {standin_commit} --json")
        check(code == 0 and not (engine_folder / "dotnet").exists() and not parts()["dotnet"]["installed"], f"cli.engine part remove: exit {code}, {printed[-3:]}")

        # 3. New project: the templates, a refused name, the check, jage new of 2d, its info
        project = work / "Pocket"
        code, out, printed = mcp.cli("project", "templates --json")
        ids = [t.get("id") for t in out[-1].get("templates", [])] if out else []
        check(code == 0 and "2d" in ids and "game" in ids, f"cli.project templates --json: exit {code}, ids {ids}")
        source = work / "external templates" / "portrait"
        shutil.copytree(root / "engine/player/tests/fixtures/portrait", source)
        code, out, printed = mcp.cli("new", f'--folder "{project}" --template "{source}" --check -- Pocket')
        check(code == 0 and out and out[-1].get("ok") is True and not project.exists(), f"cli.new folder: exit {code}, {printed[-2:]}")
        code, out, printed = mcp.cli("new", f'--folder "{project}" --template 2d --check -- 9lives')
        check(code == 0 and out and out[-1].get("ok") is False and out[-1].get("error"), f"cli.new --check of a refused name: exit {code}, {printed[-2:]}")
        code, out, printed = mcp.cli("new", f'--folder "{project}" --template 2d --check -- Pocket')
        check(code == 0 and out and out[-1].get("ok") is True and not project.exists(), f"cli.new --check: exit {code}, {printed[-2:]}")
        code, out, printed = mcp.cli("new", f'Pocket --folder "{project}" --template 2d')
        check(code == 0 and (project / "project.json").is_file(), f"cli.new 2d: exit {code}, {printed[-3:]}")
        code, out, printed = mcp.cli("project", f'info "{project}" --json')
        check(code == 0 and out and out[-1].get("name") == "Pocket", f"cli.project info: exit {code}, {printed[-2:]}")

        # 5. Platforms: the module's plan, the refusal without acceptance, the licence, the install over http, ready, verify
        code, out, printed = mcp.cli("engine", "module plan twin --json")
        check(code == 0 and out and [p.get("id") for p in out[-1].get("parts", [])] == ["tool", "kit"] and out[-1].get("licence_source") == f"{base}/repository.xml",
              f"cli.engine module plan twin: exit {code}, {printed[-2:]}")
        code, out, printed = mcp.cli("engine", "module install twin --json")
        check(code == 1 and not (home / "tools" / "twin").exists(), f"cli.engine module install without --accept-licence: exit {code}, {printed[-2:]}")
        code, out, printed = mcp.cli("engine", "module licence twin --json")
        texts = out[-1].get("licences", []) if out else []
        check(code == 0 and len(texts) == 1 and texts[0].get("text") == licence_text and texts[0].get("accepted") is False, f"cli.engine module licence twin: exit {code}, {printed[-2:]}")
        prefix = texts[0].get("sha256", "")[:12] if texts else ""
        code, out, printed = mcp.cli("engine", f"module install twin --accept-licence twin-licence={prefix} --progress")
        check(code == 0 and out and out[-1].get("ok") is True and any("progress" in o for o in out), f"cli.engine module install twin --progress: exit {code}, {printed[-3:]}")
        code, out, printed = mcp.cli("engine", "module list --json")
        modules = {m.get("platform"): m for m in out[-1].get("modules", [])} if out else {}
        check(code == 0 and modules.get("twin", {}).get("state") == "ready", f"cli.engine module list: exit {code}, twin {modules.get('twin')}")
        code, out, printed = mcp.cli("engine", "module verify twin --json")
        check(code == 0 and out and all(f.get("severity") == "ok" for f in out[-1].get("findings", [])), f"cli.engine module verify twin: exit {code}, {printed[-2:]}")

        # 6. Devices: Android's through the stand-in adb, the twin's two
        code, out, printed = mcp.cli("engine", "devices --json")
        devices = out[-1].get("devices", []) if out else []
        check(code == 0 and devices and not any(d.get("asked") or d.get("usable") for d in devices) and all(d.get("why") for d in devices), f"cli.engine devices (android): exit {code}, {devices}")
        code, out, printed = mcp.cli("engine", "devices --device R5CX --json")
        asked = [d for d in (out[-1].get("devices", []) if out else []) if d.get("asked")]
        check(code == 0 and [d.get("id") for d in asked] == ["R5CX"] and asked[0].get("usable"), f"cli.engine devices --device R5CX: exit {code}, {asked}")
        ok, value = mcp.editor("project.open", {"folder": str(project)})
        check(ok, f"project.open: {value}")
        ok, value = mcp.editor("device.list", {"platform": "twin"})
        check(ok and [d.get("id") for d in value.get("devices", [])] == ["twin-1", "twin-2"] and value["devices"][0].get("usable") and not value["devices"][1].get("usable"),
              f"device.list twin: {value}")

        # Build & Run of a project without C#: the twin's export package installed, then the build installed and started on the chosen device
        code, out, printed = mcp.cli("export", f'install twin --from "{export_feed}" --json')
        check(code == 0, f"cli.export install twin: exit {code}, {printed[-3:]}")
        plain = work / "Plain"
        code, out, printed = mcp.cli("new", f'Plain --folder "{plain}" --template empty')
        check(code == 0, f"cli.new empty: exit {code}, {printed[-2:]}")
        ok, value = mcp.editor("project.open", {"folder": str(plain)})
        check(ok, f"project.open Plain: {value}")
        ok, value = mcp.editor("build.and-run", {"platform": "twin", "device": "Twin One", "wait": True})
        launch = value.get("result", {}).get("launch", {}) if ok and isinstance(value, dict) else {}
        check(ok and launch.get("device") == "twin-1" and launch.get("launched") is True and launch.get("exit_code") == 0, f"build.and-run twin: {value}")
        ok, value = mcp.editor("build.and-run", {"platform": "twin", "device": "twin-2", "wait": True})
        check(not ok, f"build.and-run on the unauthorized device is refused: {value}")

        # the first start: the tour's steps by command and the manual's pages
        ok, value = mcp.editor("tour.start", {})
        check(ok and value.get("active") and value.get("step") == 1, f"tour.start: {value}")
        ok, value = mcp.editor("tour.next", {})
        check(ok and value.get("step") == 2 and value.get("advance") == "play", f"tour.next: {value}")
        ok, value = mcp.editor("tour.skip", {})
        ok2, status = mcp.editor("tour.status", {})
        check(ok and ok2 and status.get("done") is True and status.get("active") is False, f"tour.skip then tour.status: {value} {status}")
        ok, value = mcp.editor("help.manual", {"chapter": 39})
        check(ok and value.get("opened") is False and os.path.isfile(value.get("page", "")), f"help.manual 39: {value}")
        code, out, printed = mcp.cli("manual", "list --json")
        check(code == 0 and out and any(c.get("number") == 39 for c in out[-1].get("chapters", [])), f"cli.manual list --json: exit {code}, {printed[-2:]}")
    finally:
        mcp.close()
        server.shutdown()

    # the editor as a launcher starts it after Create, then Play of the new project with its first compile
    log = work / "editor.log"
    started = run(jage, "editor", str(project), "--headless", "--frames", "3", "--created-from", "2d", "--started-at", str(int(time.time() * 1000)), "--log", str(log), cwd=work, env=env)
    text = log.read_text(encoding="utf-8", errors="replace") if log.is_file() else ""
    check(started.returncode == 0 and "start: create " in text, f"jage editor --created-from --started-at: exit {started.returncode}, start lines {[l for l in text.splitlines() if 'start:' in l]}")
    played_log = work / "play.log"
    played = run(jage, "editor", str(project), "--headless", "--frames", "4", "--play", "--log", str(played_log), cwd=work, env=env)
    text = played_log.read_text(encoding="utf-8", errors="replace") if played_log.is_file() else ""
    check(played.returncode == 0 and "start: play-first " in text and "play: compiled " in text,
          f"jage editor --play: exit {played.returncode} {played.stdout.strip()[-300:]}, lines {[l for l in text.splitlines() if 'start:' in l or 'play:' in l][-6:]}")
    for line in (l for l in text.splitlines() if "start: " in l):
        print(f"    {line.strip()}")

for f in findings:
    print(f"cli.start_twins: {f}")
sys.exit(1 if findings else 0)
