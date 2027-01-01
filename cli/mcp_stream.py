"""cli.mcp_stream: `jage mcp` writes its answers to standard output and nothing else, whatever a tool prints, and a tool's text stands in its answer
(manual 14, "The answer of a cli.* tool"). A project opens the same by a relative and an absolute path: its start scene is active, Play starts, and the
folders of a project nobody scanned are known. Usage: mcp_stream.py <jage>."""
import json
import os
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

jage = os.path.abspath(sys.argv[1])
findings = []


def tool(name, args):
    return ("tools/call", {"name": name, "arguments": {"args": args}})


with temp_dir("mcp-stream") as work:
    root = pathlib.Path(work)
    (root / "taken").write_text("a file\n", encoding="utf-8")
    # what prints, what fails, what stays in the server's process, and the usage
    calls = [("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "cli.mcp_stream", "version": "1"}}),
             tool("cli.version", ""), tool("cli.docs", "--out taken"), tool("cli.profile", "--out capture.txt"), tool("cli.version", "--help"),
             tool("cli.report", 'scrub --text "note: a/../b"'),
             tool("cli.quality", 'report --set shadows.level_ends={"metres":[4, 10, 16]}')]
    lines = [json.dumps({"jsonrpc": "2.0", "id": i, "method": m, "params": p}) for i, (m, p) in enumerate(calls)]
    run = subprocess.run([jage, "mcp", "--allow", str(root)], input="\n".join(lines) + "\n", capture_output=True, text=True, encoding="utf-8", errors="replace", cwd=root,
                         env=dict(os.environ, JAGE_BATCH="1"), timeout=240)
    if run.returncode != 0:
        findings.append(f"jage mcp ends with {run.returncode}: {run.stderr[-1000:]}")
    answers = {}
    for line in run.stdout.splitlines():
        try:
            message = json.loads(line)
        except json.JSONDecodeError:
            message = None
        if isinstance(message, dict) and message.get("jsonrpc") == "2.0" and message.get("id") in range(len(calls)):
            answers[message["id"]] = message.get("result", {})
        else:
            findings.append(f"a line of standard output is no answer: {line[:200]!r}")
    texts = {}
    for i in range(1, len(calls)):
        content = answers.get(i, {}).get("content", [])
        texts[i] = json.loads(content[0]["text"]) if content and content[0].get("text", "").startswith("{") else {}
        if "exit_code" not in texts[i]:
            findings.append(f"{calls[i][1]['name']} {calls[i][1]['arguments']['args']!r} gave no exit code: {answers.get(i)}")
    typed = subprocess.run([jage, "version"], capture_output=True, text=True, encoding="utf-8", cwd=root, check=True, timeout=120).stdout
    if texts[1].get("output", "").splitlines() != typed.splitlines():
        findings.append(f"cli.version answers {texts[1]}, a terminal reads {typed!r}")
    if not answers.get(2, {}).get("isError") or "docs: cannot write an output file" not in texts[2].get("diagnostics", ""):
        findings.append(f"a failing cli.docs does not say why: {answers.get(2)}")
    if texts[3].get("exit_code") != 0 or not (root / "capture.txt").is_file():
        findings.append(f"cli.profile wrote no capture: {answers.get(3)}")
    if "usage: jage version" not in texts[4].get("help", ""):
        findings.append(f"cli.version --help gives no usage: {texts[4]}")
    if texts[5].get("exit_code") != 0 or '"text"' not in texts[5].get("output", ""):
        findings.append(f"cli.report refused the text: {texts[5]}")
    if texts[6].get("exit_code") != 0:
        findings.append(f"cli.quality refused the setting: {texts[6]}")

with temp_dir("mcp-project") as work:
    root = pathlib.Path(work)
    for given in ("Relative", str(root / "Absolute")):
        made = subprocess.run([jage, "new", pathlib.Path(given).name, "--folder", given, "--template", "empty"], capture_output=True, text=True, encoding="utf-8", errors="replace", cwd=root, timeout=240)
        if made.returncode != 0:
            findings.append(f"jage new {given} ends with {made.returncode}: {made.stderr[-600:]}")
            continue
        models = root / given / "assets" / "models"
        models.mkdir(parents=True)
        (models / "notes.txt").write_text("a source\n", encoding="utf-8")
        steps = [("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "cli.mcp_stream", "version": "1"}}),
                 *(("tools/call", {"name": name, "arguments": args}) for name, args in (("asset.view", {"folder": "models"}), ("play.start", {}), ("play.stop", {})))]
        lines = [json.dumps({"jsonrpc": "2.0", "id": i, "method": m, "params": p}) for i, (m, p) in enumerate(steps)]
        run = subprocess.run([jage, "mcp", "--project", given], input="\n".join(lines) + "\n", capture_output=True, text=True, encoding="utf-8", errors="replace", cwd=root,
                             env=dict(os.environ, JAGE_BATCH="1"), timeout=480)
        results = {m["id"]: m.get("result", {}) for m in map(json.loads, run.stdout.splitlines()) if "id" in m}
        for i, (_, params) in enumerate(steps[1:], start=1):
            if results.get(i, {"isError": True}).get("isError"):
                findings.append(f"jage mcp --project {given}: {params['name']} fails: {results.get(i)} {run.stderr[-600:]}")

for finding in findings:
    print("cli.mcp_stream: " + finding)
print(f"cli.mcp_stream: {len(calls)} calls, {len(findings)} findings")
sys.exit(1 if findings else 0)
