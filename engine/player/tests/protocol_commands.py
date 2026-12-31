"""The CLI and MCP reader return the same interrupted run without a project or window."""
import json
import os
import pathlib
import subprocess
import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

cli, writer = sys.argv[1:]
env = dict(os.environ, JAGE_BATCH="1")
with temp_dir("protocol") as folder:
    path = str(pathlib.Path(folder) / "run.csv")
    subprocess.run([writer, "--abrupt", path], env=env, check=True, timeout=30)
    command = subprocess.run([cli, "protocol", "summary", path], env=env, check=True, capture_output=True, text=True, timeout=30)
    expected = json.loads(command.stdout)
    request = {"jsonrpc": "2.0", "id": 1, "method": "tools/call",
               "params": {"name": "player.protocol.summary", "arguments": {"file": path}}}
    response = subprocess.run([cli, "mcp", "--allow-read", str(folder)], input=json.dumps(request) + "\n", env=env, check=True, capture_output=True, text=True, timeout=30)
    result = json.loads(response.stdout)["result"]
    assert not result["isError"], result
    actual = json.loads(result["content"][0]["text"])
    assert actual == expected, (actual, expected)
    assert actual["complete"] is False and actual["intervals"] == 1 and actual["last_time_s"] == 1, actual
    print(f"CLI and MCP summaries agree: {actual['intervals']} flushed interval, complete={actual['complete']}")
