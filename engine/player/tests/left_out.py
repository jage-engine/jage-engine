"""jage play --left-out, the list jage build hands its shader census runs (manual 28, "Shader census"): a file that is no JSON array of paths ends
with exit code 2; with the list a run asks the shaders and lists the pipelines of the project without its development scene, whose graph material
and water it asks and lists without. Usage: left_out.py <jage> <fixture project> <shader graph>"""
import json
import os
import pathlib
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from graphics_device import no_device, skip_without_device  # noqa: E402
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

cli, fixture, graph = sys.argv[1:]


def jage(*args, code=0, timeout=900):
    r = subprocess.run([cli, *map(str, args)], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)
    if r.returncode != code and no_device(r.stdout + r.stderr):
        skip_without_device("player.left_out beyond its refusals", r.stdout + r.stderr)
    assert r.returncode == code, (args, r.returncode, (r.stdout + r.stderr)[-3000:])
    return r.stdout + r.stderr


def write(file, value):
    file.parent.mkdir(parents=True, exist_ok=True)
    file.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def census(folder, project, tag, *options):
    requests, pipelines = folder / f"{tag}.txt", folder / f"{tag}.list"
    jage("play", project, "--offscreen", "--frames", "2", "--fixed-hz", "60", "--size", "64x64", "--low-dpi", "--audio-device", "none",
         "--shader-requests", requests, "--pipeline-list", pipelines, *options)
    asked = {line.split("\t", 2)[2] for line in requests.read_text(encoding="utf-8").splitlines()}
    listed = set(jage("rhi-pipelines", pipelines).splitlines())
    print(f"{tag}: {len(asked)} shaders asked, {len(listed)} lines of pipelines listed")
    return asked, listed


with temp_dir("left-out") as name:
    work = pathlib.Path(name)
    project = work / "project"
    copy_project(fixture, project)
    for text in (None, "{}", '["assets/dev/tint.material.json"', '["scenes/greybox/", 3]'):
        file = work / "refused.json"
        if text is not None:
            file.write_text(text, encoding="utf-8")
        said = jage("play", project, "--headless", "--frames", "1", "--left-out", file, code=2, timeout=120)
        assert "--left-out: " in said and "is no JSON array of paths" in said, (text, said)
    jage("assets", "scan", "--project", project)
    before = census(work, project, "before")

    write(project / "assets/dev/tint.material.json", {"version": 2, "name": "", "shader": "ShaderGraph", "graph": "dev/panel.shadergraph.json", "properties": {}})
    shutil.copyfile(graph, project / "assets/dev/panel.shadergraph.json")
    write(project / "scenes/greybox/scene.json", {"format": "jage-scene", "version": 1, "name": "greybox", "kind": "scene", "objects": ["aaaaab"], "next_id": 2})
    write(project / "scenes/greybox/objects/aaaaab.json", {"id": "aaaaab", "stable": "5f1a2e00000001ab", "name": "Pond", "components": {"Transform": {}, "Water": {}}, "children": []})
    listing = json.loads((project / "project.json").read_text(encoding="utf-8"))
    listing["documents"].append({"name": "greybox", "kind": "scene", "path": "scenes/greybox", "boot": False, "persistent": False, "ship": False, "ship_development": True})
    write(project / "project.json", listing)
    jage("assets", "scan", "--project", project)
    write(work / "left-out.json", ["assets/dev/panel.shadergraph.json", "assets/dev/tint.material.json", "scenes/greybox/"])
    left = census(work, project, "left-out", "--left-out", work / "left-out.json")
    whole = census(work, project, "whole")

    def graphs(asked):
        return {line for line in asked if "shadergraph/sg_" in line}

    def ocean(listed):
        return {line for line in listed if "csEvolve" in line}

    assert graphs(whole[0]) and not graphs(left[0]), (len(graphs(whole[0])), graphs(left[0]))
    assert ocean(whole[1]) and not ocean(left[1]), (len(ocean(whole[1])), ocean(left[1]))
    assert left == before, [sorted(a ^ b)[:10] for a, b in zip(left, before)]
print("left out: no shader of the development scene's graph, no pipeline of its water, and the run asks and lists what the project asks and lists without the scene")
