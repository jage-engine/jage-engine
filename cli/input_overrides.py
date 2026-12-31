"""Tests for `jage input-overrides` and MCP tool `cli.input-overrides` (manual 22, Overrides)."""
import json
import os
import pathlib
import queue
import subprocess
import sys
import threading

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

jage = os.path.abspath(sys.argv[1])
env = dict(os.environ, JAGE_BATCH="1")


def run_cli(*args, cwd):
    return subprocess.run(
        [jage, *args],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        cwd=cwd,
        env=env,
        timeout=240,
    )


def parse_json_out(proc):
    text = proc.stdout.strip()
    assert text, f"empty stdout (rc={proc.returncode}, stderr={proc.stderr!r})"
    return json.loads(text)


with temp_dir("input-overrides") as work:
    root = pathlib.Path(work)
    fixture = root / "InputFixture"

    created = run_cli("new", "InputFixture", "--folder", str(fixture), cwd=root)
    assert created.returncode == 0, (created.returncode, created.stdout, created.stderr)

    # Each control of the template drives one action, so no press is read as two.
    template_actions = json.loads((fixture / "assets" / "input" / "controls.actions.json").read_text(encoding="utf-8"))["actions"]
    bound = [b["path"] for a in template_actions for b in a["bindings"] if b.get("path")]
    shared = sorted({p for p in bound if bound.count(p) > 1})
    print(f"template controls: {len(bound)} bindings, shared by two actions: {shared}")
    assert not shared, ("controls bound to two actions", shared)

    # Add a [Component(version: 2)] + [Migration] pair to prove input-overrides loads through ScriptHost.
    game_cs = fixture / "source" / "Game.cs"
    src = game_cs.read_text(encoding="utf-8")
    src = "using System.Text.Json.Nodes;\n" + src + (
        "\nnamespace InputFixture\n{\n"
        "    [Component(version: 2)]\n"
        "    public partial struct OverrideFixtureData { public int value; }\n"
        "    public static class OverrideFixtureMigrations\n"
        "    {\n"
        "        [Migration(typeof(OverrideFixtureData), 1)]\n"
        "        public static void MigrateFrom1(JsonObject o) { o[\"value\"] = 1; }\n"
        "    }\n"
        "}\n"
    )
    game_cs.write_text(src, encoding="utf-8")

    built = run_cli("script", "build", "--project", str(fixture), cwd=root)
    assert built.returncode == 0, (built.returncode, built.stdout, built.stderr)

    # Case 1: get with no override file -> exit 0, valid jage-input-overrides v1 JSON with empty maps.
    r1 = run_cli("input-overrides", "get", str(fixture), "--json", cwd=root)
    assert r1.returncode == 0, (r1.returncode, r1.stdout, r1.stderr)
    d1 = parse_json_out(r1)
    assert d1["document"] == {"format": "jage-input-overrides", "version": 1, "maps": []}, d1
    assert d1["dropped"] == [], d1

    # Case 2: set valid binding, then refuse unknown map and unknown action leaving --file untouched.
    # Flight owns V and leaves F available to Boost.
    flight = run_cli(
        "input-overrides", "set", str(fixture), "--file", str(root / "flight.json"),
        "--map", "controls", "--action", "Boost", "--index", "0", "--path", "<Keyboard>/v",
        "--policy", "refuse", "--json", cwd=root,
    )
    assert flight.returncode == 1, (flight.returncode, flight.stdout, flight.stderr)
    occupied = parse_json_out(flight)
    assert occupied["reason"] == "conflict" and [c["action"] for c in occupied["conflicts"]] == ["Fly"], occupied
    ov_file = root / "overrides.json"
    r2 = run_cli(
        "input-overrides", "set", str(fixture),
        "--file", str(ov_file), "--map", "controls", "--action", "Boost", "--index", "0", "--path", "<Keyboard>/f", "--json",
        cwd=root,
    )
    assert r2.returncode == 0, (r2.returncode, r2.stdout, r2.stderr)
    d2 = parse_json_out(r2)
    assert d2["state"] == "completed" and d2["reason"] == "none", d2
    assert d2["path"] == "<Keyboard>/f" and d2["previous_path"] == "<Keyboard>/b", d2
    assert d2["conflicts"] == [] and d2["dropped"] == [], d2
    saved_bytes = ov_file.read_bytes()
    saved_doc = json.loads(saved_bytes.decode("utf-8"))
    assert saved_doc["maps"][0]["name"] == "controls", saved_doc
    entry = saved_doc["maps"][0]["actions"][0]["bindings"][0]
    assert entry["index"] == 0 and entry["was"]["path"] == "<Keyboard>/b" and entry["now"]["path"] == "<Keyboard>/f", entry

    bad_map = run_cli(
        "input-overrides", "set", str(fixture),
        "--file", str(ov_file), "--map", "Missing", "--action", "Boost", "--index", "0", "--path", "<Keyboard>/f", "--json",
        cwd=root,
    )
    assert bad_map.returncode == 1 and ov_file.read_bytes() == saved_bytes, (bad_map.returncode, bad_map.stdout, bad_map.stderr)

    bad_act = run_cli(
        "input-overrides", "set", str(fixture),
        "--file", str(ov_file), "--map", "controls", "--action", "Missing", "--index", "0", "--path", "<Keyboard>/f", "--json",
        cwd=root,
    )
    assert bad_act.returncode == 1 and ov_file.read_bytes() == saved_bytes, (bad_act.returncode, bad_act.stdout, bad_act.stderr)

    # Case 3: reset binding -> maps empty; unknown map/action exits 1.
    r3 = run_cli(
        "input-overrides", "reset", str(fixture),
        "--file", str(ov_file), "--map", "controls", "--action", "Boost", "--index", "0", "--json",
        cwd=root,
    )
    assert r3.returncode == 0, (r3.returncode, r3.stdout, r3.stderr)
    d3 = parse_json_out(r3)
    assert d3["document"]["maps"] == [] and d3["dropped"] == [], d3

    bad_reset = run_cli(
        "input-overrides", "reset", str(fixture),
        "--file", str(ov_file), "--map", "controls", "--action", "Missing", "--json",
        cwd=root,
    )
    assert bad_reset.returncode == 1, (bad_reset.returncode, bad_reset.stdout, bad_reset.stderr)

    # Case 4: apply valid v1 document -> canonicalized file matches get; malformed / wrong format exits 1 untouched.
    valid_in = root / "valid-in.json"
    valid_in.write_text(json.dumps({
        "format": "jage-input-overrides",
        "version": 1,
        "maps": [{
            "name": "controls",
            "actions": [{
                "name": "Boost",
                "bindings": [{"index": 0, "was": {"path": "<Keyboard>/b"}, "now": {"path": "<Keyboard>/r"}}],
            }],
        }],
    }), encoding="utf-8")
    r4 = run_cli("input-overrides", "apply", str(fixture), "--file", str(ov_file), "--in", str(valid_in), "--json", cwd=root)
    assert r4.returncode == 0, (r4.returncode, r4.stdout, r4.stderr)
    d4 = parse_json_out(r4)
    g4 = parse_json_out(run_cli("input-overrides", "get", str(fixture), "--file", str(ov_file), "--json", cwd=root))
    assert d4["document"] == g4["document"] and d4["dropped"] == [], (d4, g4)
    # the file keeps the tag of the document it came from, so an older build of the game still reads it
    assert json.loads(ov_file.read_text(encoding="utf-8"))["format"] == "jage-input-overrides"
    ov_before_bad = ov_file.read_bytes()

    malformed = root / "malformed.json"
    malformed.write_text("{not valid json", encoding="utf-8")
    r4_bad1 = run_cli("input-overrides", "apply", str(fixture), "--file", str(ov_file), "--in", str(malformed), "--json", cwd=root)
    assert r4_bad1.returncode == 1 and ov_file.read_bytes() == ov_before_bad, (r4_bad1.returncode, r4_bad1.stdout)

    wrong_fmt = root / "wrong-format.json"
    wrong_fmt.write_text(json.dumps({"format": "other", "version": 1, "maps": []}), encoding="utf-8")
    r4_bad2 = run_cli("input-overrides", "apply", str(fixture), "--file", str(ov_file), "--in", str(wrong_fmt), "--json", cwd=root)
    assert r4_bad2.returncode == 1 and ov_file.read_bytes() == ov_before_bad, (r4_bad2.returncode, r4_bad2.stdout)

    # Case 5: MCP tools/list and tools/call on cli.input-overrides (a second call too).
    mcp_file = root / "mcp-overrides.json"
    proc = subprocess.Popen(
        [jage, "mcp", "--allow", str(root)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        cwd=root,
        env=env,
    )
    lines = queue.Queue()

    def pump():
        for ln in proc.stdout:
            lines.put(ln)
        lines.put(None)

    threading.Thread(target=pump, daemon=True).start()
    serial = [0]

    def rpc(method, params):
        serial[0] += 1
        req_id = serial[0]
        proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params}) + "\n")
        proc.stdin.flush()
        while True:
            ln = lines.get(timeout=120)
            assert ln is not None, "jage mcp closed stdout unexpectedly"
            try:
                msg = json.loads(ln)
            except json.JSONDecodeError:
                continue
            if isinstance(msg, dict) and msg.get("jsonrpc") == "2.0" and msg.get("id") == req_id:
                return msg

    try:
        init = rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "test-overrides", "version": "1"}})
        assert "result" in init, init
        listed = rpc("tools/list", {})
        tool_names = {t["name"] for t in listed["result"]["tools"]}
        assert "cli.input-overrides" in tool_names, sorted(tool_names)

        call1 = rpc("tools/call", {
            "name": "cli.input-overrides",
            "arguments": {"args": f"set {fixture} --file {mcp_file} --map controls --action Boost --index 0 --path <Keyboard>/g --json"},
        })
        res1 = call1["result"]
        assert res1["isError"] is False, res1
        payload1 = json.loads("".join(c.get("text", "") for c in res1["content"]))
        assert payload1["exit_code"] == 0, payload1
        mcp_doc1 = json.loads(mcp_file.read_text(encoding="utf-8"))
        assert mcp_doc1["maps"][0]["actions"][0]["bindings"][0]["now"]["path"] == "<Keyboard>/g", mcp_doc1

        # the second call replaces what the first one wrote
        call2 = rpc("tools/call", {
            "name": "cli.input-overrides",
            "arguments": {"args": f"set {fixture} --file {mcp_file} --map controls --action Boost --index 0 --path <Keyboard>/h --json"},
        })
        res2 = call2["result"]
        assert res2["isError"] is False, res2
        payload2 = json.loads("".join(c.get("text", "") for c in res2["content"]))
        assert payload2["exit_code"] == 0, payload2
        mcp_doc2 = json.loads(mcp_file.read_text(encoding="utf-8"))
        assert mcp_doc2["maps"][0]["actions"][0]["bindings"][0]["now"]["path"] == "<Keyboard>/h", mcp_doc2
    finally:
        proc.stdin.close()
        proc.wait(timeout=30)

    # Case 6: stale_was across get, set without --prune, apply without --prune (incl. --in == --file), and apply --prune (incl. --in == --file).
    stale_file = root / "stale.json"
    stale_file.write_text(json.dumps({
        "format": "jage-input-overrides",
        "version": 1,
        "maps": [{
            "name": "controls",
            "actions": [{
                "name": "Boost",
                "bindings": [
                    {"index": 0, "was": {"path": "<Keyboard>/b"}, "now": {"path": "<Keyboard>/f"}},
                    {"index": 1, "was": {"path": "<Gamepad>/buttonEast"}, "now": {"path": "<Gamepad>/buttonNorth"}},
                ],
            }],
        }],
    }, indent=2), encoding="utf-8")
    stale_bytes = stale_file.read_bytes()

    # Step 1: get read-only exit 0 reporting dropped.
    r6_get = run_cli("input-overrides", "get", str(fixture), "--file", str(stale_file), "--json", cwd=root)
    assert r6_get.returncode == 0, (r6_get.returncode, r6_get.stdout, r6_get.stderr)
    d6_get = parse_json_out(r6_get)
    assert len(d6_get["document"]["maps"][0]["actions"][0]["bindings"]) == 1, d6_get
    assert any("controls/Boost[1]" in line for line in d6_get["dropped"]), d6_get
    assert stale_file.read_bytes() == stale_bytes

    # Step 2: set without --prune exits 1, lists dropped, leaves stale.json untouched.
    r6_set = run_cli(
        "input-overrides", "set", str(fixture),
        "--file", str(stale_file), "--map", "controls", "--action", "Boost", "--index", "0", "--path", "<Keyboard>/g", "--json",
        cwd=root,
    )
    assert r6_set.returncode == 1, (r6_set.returncode, r6_set.stdout, r6_set.stderr)
    d6_set = parse_json_out(r6_set)
    assert any("controls/Boost[1]" in line for line in d6_set["dropped"]), d6_set
    assert "jage input-overrides apply --prune" in d6_set["error"], d6_set
    assert stale_file.read_bytes() == stale_bytes

    # Step 3a: apply without --prune refuses both new target and in-place --in == --file.
    applied_file = root / "applied.json"
    r6_app1 = run_cli("input-overrides", "apply", str(fixture), "--file", str(applied_file), "--in", str(stale_file), "--json", cwd=root)
    assert r6_app1.returncode == 1 and not applied_file.exists(), (r6_app1.returncode, r6_app1.stdout)
    d6_app1 = parse_json_out(r6_app1)
    assert any("controls/Boost[1]" in line for line in d6_app1["dropped"]), d6_app1

    r6_app_inplace_no = run_cli("input-overrides", "apply", str(fixture), "--file", str(stale_file), "--in", str(stale_file), "--json", cwd=root)
    assert r6_app_inplace_no.returncode == 1 and stale_file.read_bytes() == stale_bytes, (r6_app_inplace_no.returncode, r6_app_inplace_no.stdout)

    # Step 3b: apply --prune succeeds for both new target and in-place --in == --file.
    r6_app2 = run_cli("input-overrides", "apply", str(fixture), "--file", str(applied_file), "--in", str(stale_file), "--prune", "--json", cwd=root)
    assert r6_app2.returncode == 0, (r6_app2.returncode, r6_app2.stdout, r6_app2.stderr)
    d6_app2 = parse_json_out(r6_app2)
    assert any("controls/Boost[1]" in line for line in d6_app2["dropped"]), d6_app2
    applied_doc = json.loads(applied_file.read_text(encoding="utf-8"))
    assert len(applied_doc["maps"][0]["actions"][0]["bindings"]) == 1, applied_doc
    assert applied_doc["maps"][0]["actions"][0]["bindings"][0]["now"]["path"] == "<Keyboard>/f", applied_doc

    r6_app_inplace = run_cli("input-overrides", "apply", str(fixture), "--file", str(stale_file), "--in", str(stale_file), "--prune", "--json", cwd=root)
    assert r6_app_inplace.returncode == 0, (r6_app_inplace.returncode, r6_app_inplace.stdout, r6_app_inplace.stderr)
    d6_app_inplace = parse_json_out(r6_app_inplace)
    assert any("controls/Boost[1]" in line for line in d6_app_inplace["dropped"]), d6_app_inplace
    pruned_doc = json.loads(stale_file.read_text(encoding="utf-8"))
    assert pruned_doc == applied_doc, (pruned_doc, applied_doc)

    # Case 7: reported_and_refused_conflict (append Brake action to fixture controls.actions.json).
    actions_path = fixture / "assets" / "input" / "controls.actions.json"
    actions_doc = json.loads(actions_path.read_text(encoding="utf-8"))
    actions_doc["actions"].append({
        "name": "Brake",
        "kind": "Button",
        "bindings": [{"path": "<Keyboard>/n"}],
    })
    actions_path.write_text(json.dumps(actions_doc, indent=2), encoding="utf-8")

    conflict_report = root / "conflict-report.json"
    r7_rep = run_cli(
        "input-overrides", "set", str(fixture),
        "--file", str(conflict_report), "--map", "controls", "--action", "Brake", "--index", "0",
        "--path", "<Keyboard>/b", "--policy", "report", "--json",
        cwd=root,
    )
    assert r7_rep.returncode == 0, (r7_rep.returncode, r7_rep.stdout, r7_rep.stderr)
    d7_rep = parse_json_out(r7_rep)
    assert d7_rep["state"] == "completed" and conflict_report.exists(), d7_rep
    assert any(c["map"] == "controls" and c["action"] == "Boost" and c["index"] == 0 and c["part"] == "whole" for c in d7_rep["conflicts"]), d7_rep

    conflict_refuse = root / "conflict-refuse.json"
    r7_ref = run_cli(
        "input-overrides", "set", str(fixture),
        "--file", str(conflict_refuse), "--map", "controls", "--action", "Brake", "--index", "0",
        "--path", "<Keyboard>/b", "--policy", "refuse", "--json",
        cwd=root,
    )
    assert r7_ref.returncode == 1 and not conflict_refuse.exists(), (r7_ref.returncode, r7_ref.stdout, r7_ref.stderr)
    d7_ref = parse_json_out(r7_ref)
    assert d7_ref["state"] == "refused" and d7_ref["reason"] == "conflict" and "document" not in d7_ref, d7_ref
    assert any(c["map"] == "controls" and c["action"] == "Boost" and c["index"] == 0 and c["part"] == "whole" for c in d7_ref["conflicts"]), d7_ref

    # Case 8: scopes are shown once an action names some, and two actions that never run together take one control.
    plain = run_cli("input-overrides", "get", str(fixture), cwd=root)
    assert plain.returncode == 0 and "scopes" not in plain.stdout and "scopes" not in d1, plain.stdout
    actions_doc["version"] = 2
    for action in actions_doc["actions"]:
        if action["name"] == "Boost":
            action["scopes"] = ["vehicle"]
        if action["name"] == "Brake":
            action["scopes"] = ["foot", "swim"]
    actions_path.write_text(json.dumps(actions_doc, indent=2), encoding="utf-8")
    r8 = run_cli("input-overrides", "get", str(fixture), "--json", cwd=root)
    assert r8.returncode == 0, (r8.returncode, r8.stdout, r8.stderr)
    shown = parse_json_out(r8)["scopes"]
    assert sorted((row["map"], row["action"], tuple(row["scopes"])) for row in shown) == [
        ("controls", "Boost", ("vehicle",)), ("controls", "Brake", ("foot", "swim"))], shown
    lines8 = run_cli("input-overrides", "get", str(fixture), cwd=root).stdout.splitlines()
    assert "controls/Boost scopes: vehicle" in lines8 and "controls/Brake scopes: foot, swim" in lines8, lines8
    r8_set = run_cli(
        "input-overrides", "set", str(fixture),
        "--file", str(root / "scopes.json"), "--map", "controls", "--action", "Brake", "--index", "0",
        "--path", "<Keyboard>/b", "--policy", "refuse", "--json",
        cwd=root,
    )
    assert r8_set.returncode == 0 and parse_json_out(r8_set)["conflicts"] == [], (r8_set.returncode, r8_set.stdout, r8_set.stderr)

    print("cli.input_overrides: all 8 cases passed (get, set, reset, apply, MCP cli.input-overrides, stale_was with --prune, reported/refused conflict, scopes)")
