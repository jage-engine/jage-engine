"""Check the signed development and shipping layouts of the test game."""

from pathlib import Path
import json
import sys


def comparable(root, development, drawn):
    data = json.loads((Path(root) / "manifest.json").read_bytes())
    assert data.pop("development", False) is development
    # only a development build names the project's commit
    assert (data.pop("project_commit", None) is not None) is development
    assert data.pop("project_dirty", None) is None or development
    for field in ("build", "runtime", "content", "layout"):
        del data["identity"][field]
    shader_pack = "packs/jage.shaders.jagepack"
    for row in data["packs"]:
        if row["file"] == shader_pack:
            for field in ("size", "table", "packages"):
                del row[field]
    # the ranges of a start leave out the pack whose contents differ
    assert drawn == any(data["packs"][read[0]]["file"] == shader_pack for read in data["start_reads"]), "start_reads and the shader pack"
    data["start_reads"] = [read for read in data["start_reads"] if data["packs"][read[0]]["file"] != shader_pack]
    for row in data["files"][:]:
        path = row["path"]
        if path == shader_pack:
            del row["size"], row["hash"]
        elif path.startswith("shader-dependencies/"):
            assert development, path
            data["files"].remove(row)
        elif path.startswith("shaders/") and path.endswith((".slang", ".hlsl", ".hlsli", ".metal", ".msl", ".jagefn")):
            assert development != path.endswith(".jagefn"), path
            data["files"].remove(row)
    for path in ("cache/shaders/requests.idx", "cache/shaders/engine-shaders.json"):
        rows = [row for row in data["content"] if row["path"] == path]
        assert len(rows) == int(drawn and not development), path
        for row in rows:
            assert row["size"] > 16 and data["packs"][row["pack"]]["file"] == shader_pack
            data["content"].remove(row)
    return data


drawn = sys.argv[3] == "TRUE"
ship = comparable(sys.argv[1], False, drawn)
dev = comparable(sys.argv[2], True, drawn)
assert ship == dev, [field for field in set(ship) | set(dev) if ship.get(field) != dev.get(field)]
