"""jage build --shaders-only --device-table (manual 28, "Shaders only"): the option goes with --shaders-only and with --list-only alone, a name without a table is refused
with the names there are, and on a machine without a graphics device a build without it is refused as ever. With it the build ends there and says that no device played
the census; on a machine whose device answers as a table of the engine it makes the same shaders and libraries, byte for byte, and lists as many pipelines
as the census on that device. The list of pipelines itself stays out: it also describes shaders a device made and no pipeline uses.
Usage: census_device_table.py <jage> <fixture project> <platform> <graphics>"""
import hashlib
import json
import os
import pathlib
import re
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

cli, fixture, platform, graphics = sys.argv[1:]
SAID = "no graphics device played this census"


def jage(*args, code=0, blind=False):
    env = dict(os.environ, **({"JAGE_RHI_NO_NATIVE_DEVICE": "1"} if blind else {}))
    r = subprocess.run([cli, *map(str, args)], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=900, env=env)
    assert code is None or r.returncode == code, (args, r.returncode, (r.stdout + r.stderr)[-3000:])
    return r.stdout + r.stderr


def shaders(project):
    """{name: sha256} of the shaders and libraries the build compiled into the project's cache"""
    folder = project / "cache/build" / f"shaders-{platform}"
    return {p.relative_to(folder).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest() for p in folder.rglob("*")
            if p.is_file() and not p.name.endswith((".json", ".lock")) and not re.match(r"(glyphs|pipelines)-", p.name)}


def listed(said):
    return re.search(r"(\d+) pipelines listed", said)[1]


def requests(file):
    # The cache status and the first place that asked may differ.
    lines = [line.split("\t") for line in file.read_text(encoding="utf-8").splitlines()]
    assert lines and all(len(fields) >= 13 for fields in lines), lines[:1]
    return {(fields[0], *fields[2:12], *fields[13:]) for fields in lines}


def mcp(project, name, args):
    request = {"jsonrpc": "2.0", "id": 1, "method": "tools/call",
               "params": {"name": "cli." + name, "arguments": {"args": args}}}
    run = subprocess.run([cli, "mcp", "--project", str(project)], input=json.dumps(request) + "\n",
                         text=True, capture_output=True, cwd=project, encoding="utf-8", timeout=900, check=True,
                         env=dict(os.environ, JAGE_RHI_NO_NATIVE_DEVICE="1"))
    result = json.loads(run.stdout)["result"]
    assert not result["isError"], result
    reply = json.loads(result["content"][0]["text"])
    assert reply["exit_code"] == 0, reply
    return reply


with temp_dir("census-table") as name:
    work = pathlib.Path(name)
    blind, real, custom = work / "blind", work / "real", work / "custom"
    for project in (blind, real, custom):
        copy_project(fixture, project)
    unknown = jage("build", blind, "--platform", platform, "--shaders-only", "--device-table", "No Such Device", code=1)
    assert "the engine has no table of a device No Such Device" in unknown and ", it has " in unknown, unknown
    root = pathlib.Path(__file__).resolve().parents[3]
    tables = json.loads((root / "engine/rhi/data/start_devices.json").read_text(encoding="utf-8"))["tables"]
    device = next(t for t in tables if t["backend"] == graphics)
    table = device["device"]
    assert table in unknown, (table, unknown)
    assert "--device-table needs --shaders-only" in jage("build", blind, "--platform", platform, "--out", work / "out", "--device-table", table, code=1)
    assert "--device-table draws nothing" in jage("play", blind, "--headless", "--frames", "1", "--device-table", table, code=2)
    assert "needs a graphics device" in jage("build", blind, "--platform", platform, "--shaders-only", code=1, blind=True)

    told = jage("build", blind, "--platform", platform, "--shaders-only", "--device-table", table, blind=True)
    assert SAID in told, told
    made = shaders(blind)
    assert made, "the census on the table compiled nothing"
    declared = custom / "device.json"
    device["device"] = "Declared device"
    blob = {"format": "jage-device-tables", "version": 1, "tables": [device]}
    declared.write_text(json.dumps(blob), encoding="utf-8")
    via_mcp = mcp(custom, "build", f". --platform {platform} --shaders-only --device-table device.json")
    assert SAID in str(via_mcp) and device["device"] in str(via_mcp), via_mcp
    from_file = shaders(custom)
    flags = "--offscreen --shader-census --list-only --frames 3 --fixed-hz 60 --audio-device none"
    mcp(custom, "play", f". {flags} --device-table device.json --shader-requests from-mcp.txt")
    jage("play", blind, *flags.split(), "--device-table", table, "--shader-requests", work / "named.txt", blind=True)
    assert requests(custom / "from-mcp.txt") == requests(work / "named.txt")
    assert from_file == made, (len(made), len(from_file), sorted(set(made.items()) ^ set(from_file.items()))[:10])
    device["capabilities"]["unknown_flag"] = True
    declared.write_text(json.dumps(blob), encoding="utf-8")
    assert "unknown_flag" in jage("build", blind, "--platform", platform, "--shaders-only", "--device-table", declared, code=1, blind=True)
    try:
        this = json.loads(jage("rhi-info", "--backend", graphics, "--json", code=None))["start_shaders"]
    except (ValueError, KeyError):
        this = {"table": "", "differences": ["this machine has no device"]}
    if this["table"] == table and not this["differences"]:
        said = jage("build", real, "--platform", platform, "--shaders-only")
        assert SAID not in said, said
        there = shaders(real)
        assert listed(said) == listed(told), (said, told)
        assert there == made, (len(made), len(there), sorted(set(made.items()) ^ set(there.items()))[:10])
        print(f"census on a table: {len(made)} files, the ones the device itself asks for")
    else:
        print(f"census on a table: {len(made)} files; no comparison, because {this['differences'] or 'the device answers as ' + this['table']}")

    if this["table"]:
        captured = work / "captured.json"
        jage("rhi-info", "--backend", graphics, "--table", captured)
        jage("play", real, *flags.split(), "--shader-requests", work / "native.txt")
        jage("play", real, *flags.split(), "--device-table", captured, "--shader-requests", work / "replay.txt", blind=True)
        native, replay = requests(work / "native.txt"), requests(work / "replay.txt")
        assert native == replay, (len(native), len(replay), sorted(native ^ replay)[:5])
        print(f"captured table: the same {len(native)} shader requests as the graphics device")
