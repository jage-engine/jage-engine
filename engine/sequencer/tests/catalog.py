"""The sequence catalogues use the same command in the terminal and over MCP."""
import json
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

jage = sys.argv[1]


def run(*args, expected=0, **kwargs):
    result = subprocess.run([jage, *args], text=True, capture_output=True, timeout=60, **kwargs)
    assert result.returncode == expected, (args, result.returncode, result.stdout, result.stderr)
    return result.stdout


tracks = json.loads(run("sequence", "tracks"))
names = [t["name"] for t in tracks]
assert names == sorted(set(names)) and {"camera", "property", "animation", "action", "ui", "wait"} <= set(names)
actions = json.loads(run("sequence", "actions"))
signal = next(a for a in actions if a["name"] == "signal")
assert signal["shape"] == "instant" and [p["name"] for p in signal["parameters"]] == ["name", "payload"]
assert signal["parameters"][1]["default"] == ""
run("sequence", "tracks", "--bad", expected=2)
run("sequence", "actions", "--project", expected=2)
with temp_dir("sequence-catalog") as folder:
    run("sequence", "actions", "--project", str(folder), expected=1)
    (Path(folder) / "project.json").write_text('{"name":"Sample"}', encoding="utf-8")
    assert actions == json.loads(run("sequence", "actions", "--project", str(folder)))

requests = [{"jsonrpc": "2.0", "id": i, "method": "tools/call",
             "params": {"name": "cli.sequence", "arguments": {"args": command}}}
            for i, command in enumerate(("tracks", "actions"), 1)]
with temp_dir("sequence-catalog-mcp") as folder:
    lines = run("mcp", "--allow", str(folder), input="".join(json.dumps(r) + "\n" for r in requests), cwd=folder).splitlines()
decoded = [json.loads(line) for line in lines]
for i, catalogue in enumerate((tracks, actions), 1):
    reply = next(d for d in decoded if isinstance(d, dict) and d.get("id") == i)
    assert not reply["result"].get("isError"), reply
    assert json.loads(json.loads(reply["result"]["content"][0]["text"])["output"]) == catalogue, lines

if sys.argv[2:] == ["server"]:
    run("sequence", "bench", expected=3)
    sys.exit(0)

bench = json.loads(run("sequence", "bench", "--profile", "deck"))
assert (bench["profile"], bench["tier"], bench["skinned"], bench["tracks"]) == ("deck", "deck", 5, 20)
assert bench["mean_ns"] > 0 and bench["p95_ns"] > 0
assert sum(row["tracks"] for row in bench["breakdown"]) == 20
assert {row["kind"] for row in bench["breakdown"]} == {"camera", "animation", "property", "activation", "transform"}
assert all(row["ns_per_track"] > 0 for row in bench["breakdown"])
run("sequence", "bench", "--profile", "unknown", expected=2)
