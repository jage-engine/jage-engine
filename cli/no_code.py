"""`jage mcp --no-code` over stdio and `jage editor --mcp-no-code` over an attached client: the tools closed are exactly the declared list, each says why, the rest is served, and
no process a call starts loads the project's C#, while the editor itself keeps it (manual 14, "Project code")."""
import json
import os
import pathlib
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

CLI = {"bench", "build", "input-overrides", "memory", "play", "run", "save", "script", "sequence", "serve", "steam", "tool"}
# a module of the build or a profile without the player and the scripting may leave some out, never add one
jage = os.path.abspath(sys.argv[1])
env = dict(os.environ, JAGE_BATCH="1")


def serve(root, options, calls):
    lines = [json.dumps({"jsonrpc": "2.0", "id": i, "method": m, "params": p}) for i, (m, p) in enumerate(calls)]
    r = subprocess.run([jage, "mcp", *options], input="\n".join(lines) + "\n", capture_output=True, text=True, encoding="utf-8", errors="replace", cwd=root, env=env, timeout=240)
    assert r.returncode == 0, (r.returncode, r.stderr[-2000:])
    answers = {}
    for line in r.stdout.splitlines():
        value = json.loads(line)
        if "id" in value:
            answers[value["id"]] = value["result"]
    return answers


def tool(name, **arguments):
    return ("tools/call", {"name": name, "arguments": arguments})


def attached(root, game, marker):
    """The person's editor loads the project's C#; its client's calls and the jage they start load none of it."""
    attach = root / "attach.json"
    editor = subprocess.Popen([jage, "editor", game, "--headless", "--attach", "--attach-file", str(attach), "--mcp-no-code"], env=dict(env, JAGE_DEBUG_DIR=str(root / "debug"), CI="1"),
                              cwd=root, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        limit = time.monotonic() + 120
        while not attach.exists() and editor.poll() is None and time.monotonic() < limit:
            time.sleep(0.05)
        assert attach.exists(), "the editor offered no attach file"
        while not marker.exists() and editor.poll() is None and time.monotonic() < limit:  # the types load beside the frames
            time.sleep(0.05)
        assert marker.exists(), "the person's editor did not load the project's C#"
        marker.unlink()
        a = serve(root, ["--attach", str(attach)], [tool("cli.sequence", args="actions --project ."), tool("play.start"), tool("cli.project", args="info . --json"), tool("scene.list"), tool("window.quit")])
        for i, name in ((0, "cli.sequence"), (1, "play.start")):
            assert a[i]["isError"] and a[i]["content"][0]["text"] == name + " runs project code; this MCP server was started with --no-code", a[i]
        assert not a[2].get("isError") and "NoCode" in a[2]["content"][0]["text"] and not a[3].get("isError"), (a[2], a[3])
        assert not marker.exists(), "the jage of a call loaded the project's C#"
        editor.wait(timeout=60)
    finally:
        if editor.poll() is None:
            editor.kill()
            editor.wait()


with temp_dir("no-code") as work:
    root = pathlib.Path(work)
    made = subprocess.run([jage, "new", "NoCode", "--folder", str(root / "game")], capture_output=True, text=True, cwd=root, env=env, timeout=240)
    assert made.returncode == 0, (made.stdout, made.stderr)
    game = str(root / "game")
    built = lambda: sorted(str(f) for f in (root / "game" / "cache" / "code").rglob("*"))  # `jage new` writes the engine's props there
    before = built()
    a = serve(game, ["--project", game, "--no-code"], [("tools/list", {}), tool("play.start"), tool("cli.build", args="--help"), tool("cli.script", args="build"), tool("scene.list"), tool("cli.version")])
    marked = {t["name"] for t in a[0]["tools"] if "Runs project code" in t["description"]}
    cli = {n[4:] for n in marked if n.startswith("cli.")}
    assert cli == CLI & {t["name"][4:] for t in a[0]["tools"]}, sorted(cli ^ CLI)
    for i, name in ((1, "play.start"), (2, "cli.build"), (3, "cli.script")):
        text = a[i]["content"][0]["text"]
        assert a[i]["isError"] and text == name + " runs project code; this MCP server was started with --no-code", text
    for i in (4, 5):
        assert not a[i].get("isError"), a[i]
    assert built() == before, "a closed call built the project"
    a = serve(game, ["--project", game], [tool("cli.build", args="--help")])
    assert not a[0].get("isError"), a[0]
    refused = subprocess.run([jage, "mcp", "--attach", "none", "--no-code"], capture_output=True, text=True, cwd=root, env=env, timeout=60)
    assert refused.returncode == 2 and "--mcp-no-code" in refused.stdout + refused.stderr, (refused.returncode, refused.stderr)
    # code that shows it ran: an initializer of the module, which a load of the assembly alone starts
    marker = root / "loaded.txt"
    (root / "game" / "source" / "Loaded.cs").write_text("#pragma warning disable CA2255\ninternal static class Loaded\n{\n    [System.Runtime.CompilerServices.ModuleInitializer]\n    internal static void Mark() => "
                                                        "System.IO.File.WriteAllText(" + json.dumps(str(marker)) + ", \"ran\");\n}\n", encoding="utf-8")
    code = subprocess.run([jage, "script", "build", game], capture_output=True, text=True, encoding="utf-8", errors="replace", cwd=root, env=env, timeout=400)
    assert code.returncode == 0, (code.stdout[-2000:], code.stderr[-2000:])
    marker.unlink(missing_ok=True)
    a = serve(game, ["--project", game, "--no-code"], [tool("cli.project", args="info . --json"), tool("scene.list")])
    assert not a[0].get("isError") and "NoCode" in a[0]["content"][0]["text"] and not a[1].get("isError") and not marker.exists(), "a server without project code loaded the project's C#"
    attached(root, game, marker)
print("jage mcp --no-code closes " + str(len(marked)) + " tools")
