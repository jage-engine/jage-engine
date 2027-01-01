"""Exercise the file layout with Git and compare terminal and MCP results."""
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_git import isolated_git  # noqa: E402
from test_temp import temp_dir  # noqa: E402

engine, fixtures = map(os.path.abspath, sys.argv[1:])


def run(*args, expected=0, body=None):
    process = subprocess.run(args, cwd=root, input=body, text=True, encoding="utf-8", capture_output=True, timeout=120)
    if process.returncode != expected:
        raise RuntimeError(f"{args} returned {process.returncode} with {process.stdout[-800:]} {process.stderr[-800:]}")
    return process.stdout


with temp_dir("network-tools") as folder, isolated_git():
    root = Path(folder)
    (root / "roads").mkdir()
    path = "roads/test.network.json"
    target = root / path

    def git(*args, expected=0):
        return run("git", "-c", "user.name=test", "-c", "user.email=test", *args, expected=expected)

    git("init", "-q")
    for variant, name in enumerate(("base", "first", "other", "same")):
        if variant:
            git("checkout", "-q", "-b", name, "base")
        target.write_bytes(run(fixtures, "fixture", str(variant)).encode())
        git("add", path)
        git("commit", "-q", "-m", name)
        if not variant:
            git("tag", "base")
    git("checkout", "-q", "first")
    git("merge", "--no-edit", "other")
    merged = json.loads(target.read_bytes())
    assert [w["points"][1]["at"][1] for w in merged["ways"]] == [1, 0, 0, 0, 2]
    git("merge", "--no-edit", "same", expected=1)
    conflict = target.read_text(encoding="utf-8").splitlines()
    markers = [i for i, line in enumerate(conflict) if line.startswith(("<<<<<<<", "=======", ">>>>>>>"))]
    assert len(markers) == 3 and markers[2] - markers[0] == 4

    survey = "roads/base.network.json"
    (root / survey).write_text(json.dumps(merged), encoding="utf-8")
    hand = {"format": "jage-network", "version": 1, "base": [survey],
            "edits": [{"on": "w0.b", "was": {"at": [10, 0]}, "set": {"at": [10, 7]}}]}
    target.write_text(json.dumps(hand), encoding="utf-8")
    calls = [("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "roads", "version": "1"}})]
    terminal = {}
    for i, verb in enumerate(("check", "show"), 1):
        terminal[i] = json.loads(run(engine, "network", verb, path))
        assert terminal[i]["ok"] and terminal[i]["ways"] == 5
        assert terminal[i]["problems"][0]["field"] == "at"
        calls.append(("tools/call", {"name": "cli.network", "arguments": {"args": f"{verb} {path}"}}))
    assert terminal[2]["network"]["ways"][0]["points"][1]["at"] == [10, 7]
    barrier_file = "roads/edge.network.json"
    wall = {"id": "bank", "kind": "wall", "from": None, "to": None,
            "points": [{"id": "a", "at": [0, 0]}, {"id": "b", "at": [12, 0]}],
            "barrier": {"railing": True, "openings": [{"at": 4, "width": 2, "gate": True}]}}
    (root / barrier_file).write_text(json.dumps({"format": "jage-network", "version": 1, "ways": [wall]}), encoding="utf-8")
    reply_id = len(calls)
    terminal[reply_id] = answer = json.loads(run(engine, "network", "barriers", barrier_file))
    assert answer["ok"] and answer["triangles"] > 0 and answer["gates"][0]["pivot"] == [3, 0, 0]
    calls.append(("tools/call", {"name": "cli.network", "arguments": {"args": f"barriers {barrier_file}"}}))
    town = {"format": "jage-network", "version": 1, "ways": [{
        "id": "w", "kind": "town-street", "from": None, "to": None,
        "points": [{"id": "a", "at": [0, 0]}, {"id": "b", "at": [0, 60]}]}]}
    town["things"] = [{"id": "tree", "at": [0, 30], "shape": {"round": 0.4}}]
    (root / "roads/street.network.json").write_text(json.dumps(town), encoding="utf-8")
    terminal[len(calls)] = street_result = json.loads(run(engine, "network", "street", "roads/street.network.json"))
    assert street_result["ok"] and street_result["triangles"] > 0 and street_result["inlets"]
    assert street_result["feet"][0]["answer"] == "island"
    assert street_result["contacts"] == [{"id": "tree", "on": "w", "metre": 30, "answer": "island", "inLane": True}]
    calls.append(("tools/call", {"name": "cli.network", "arguments": {"args": "street roads/street.network.json"}}))
    rail_file = "roads/railway.network.json"
    (root / rail_file).write_bytes(Path(__file__).with_name("railway.network.json").read_bytes())
    for suffix in ("", " roads/changes.json"):
        changes = [{"op": "set", "on": "branch", "set": {"rail": {"divertFrom": False, "bufferTo": True}}}]
        (root / "roads/changes.json").write_text(json.dumps(changes), encoding="utf-8")
        args = f"railway {rail_file} 12{suffix}"
        terminal[len(calls)] = report = json.loads(run(engine, "network", *args.split()))
        assert report["ok"] and len(report["crossings"]) == 1
        assert report["trains"][1]["path"] == (["main"] if suffix else ["main", "branch"])
        assert abs(report["trains"][1]["travel"] - 800 / 3) < 1e-8
        assert report["switches"][0]["divert"] == (not suffix)
        assert ("hand" in report) == bool(suffix)
        calls.append(("tools/call", {"name": "cli.network", "arguments": {"args": args}}))
    broken = json.loads((root / rail_file).read_bytes())
    broken["ways"][1]["from"] = {"on": "road", "at": "r+15"}
    bad = "roads/attached.network.json"
    (root / bad).write_text(json.dumps(broken), encoding="utf-8")
    street = json.loads(run(engine, "network", "street", bad))
    partial = json.loads(run(engine, "network", "railway", bad, expected=1))
    assert street["triangles"] > 0 and street["ok"] and not partial["ok"]
    assert [t["way"] for t in partial["tracks"]] == ["high", "main"]
    assert street["problems"][0]["sentence"] == partial["problems"][0]["sentence"] == (
        "Attach branch to another track or cross the road without snapping.")
    assert json.loads((root / bad).read_bytes()) == broken
    broken["ways"][1]["from"] = {"on": "main", "at": "b"}
    broken["ways"][1]["points"] = [{"id": "p", "at": [220, -1], "y": 0}]
    broken["stretches"] = broken["stretches"][:1]
    (root / bad).write_text(json.dumps(broken), encoding="utf-8")
    for action in ("check", "railway", "street"):
        short = json.loads(run(engine, "network", action, bad, expected=0 if action == "street" else 1))
        assert short["ok"] == (action == "street")
        assert short["problems"][0]["sentence"] == "Move branch farther from main to make room for a switch."
        if action == "railway":
            assert len(short["tracks"]) == 2 and len(short["trains"]) == 2 and not short["switches"]
    live = len(calls)
    for command in [f"railway-open {rail_file}", "railway-control 1 0 main gates off",
                    "railway-control 1 0 branch from off", "railway-control 1 40 branch from off",
                    "railway-control 1 40.4 branch from off", "railway-close 1"]:
        calls.append(("tools/call", {"name": "cli.network", "arguments": {"args": command}}))
    stream = "".join(json.dumps({"jsonrpc": "2.0", "id": i, "method": m, "params": p}) + "\n" for i, (m, p) in enumerate(calls))
    answers = {m["id"]: m["result"] for m in map(json.loads, run(engine, "mcp", "--allow", str(root), body=stream).splitlines())}
    replies = [json.loads(json.loads(answers[live + i]["content"][0]["text"])["output"]) for i in range(6)]
    assert replies[0]["handle"] == 1 and replies[1]["ok"] and not replies[2]["ok"]
    assert replies[3]["ok"] and abs(replies[4]["position"] - 0.5) < 1e-8 and replies[5]["ok"]
    for i in terminal:
        reply = json.loads(answers[i]["content"][0]["text"])
        assert reply["exit_code"] == 0 and json.loads(reply["output"]) == terminal[i]
    target.write_text('{"format":"jage-network","version":2}', encoding="utf-8")
    assert not json.loads(run(engine, "network", "check", path, expected=1))["ok"]
