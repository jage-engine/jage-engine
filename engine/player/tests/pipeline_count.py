"""How many pipelines the census lists for a new game of the co-op template, by quality tier (manual 28, "The pipeline ceiling"), and that a census above its
ceiling ends before it compiles a shader. A change that needs more pipelines raises the counts here and says for what.
usage: pipeline_count.py <jage> <share/jage>"""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from graphics_device import no_device, skip_without_device  # noqa: E402
from test_temp import temp_dir  # noqa: E402

cli, share = Path(sys.argv[1]).resolve(), Path(sys.argv[2])
brought = json.loads((share / "compiled-shaders/start.json").read_text(encoding="utf-8"))  # the engine's own shaders, which every start asks for
METAL = {"high": 176, "medium": 173, "deck": 138, "low": 138}  # other backends list what their devices take
HANG_S = 600  # a hang guard, not a measure

with temp_dir("player-pipeline-count") as folder:
    root = Path(folder).resolve()
    home = root / "profile"
    home.mkdir()
    env = dict(os.environ, HOME=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"), JAGE_USER_DATA_DIR=str(home / "data"), JAGE_SHADER_CACHE=str(home / "shaders"),
               XDG_DATA_HOME=str(home), LOCALAPPDATA=str(home), APPDATA=str(home), JAGE_CACHE_SERVER="off", MTL_SHADER_VALIDATION="0")

    def run(*args, code=0, **more):
        p = subprocess.run([cli, *args], cwd=root, env=dict(env, **more), text=True, capture_output=True, encoding="utf-8", errors="replace", timeout=HANG_S)
        said = p.stdout + p.stderr
        if p.returncode == 3 and no_device(said):
            skip_without_device("the pipelines of a new game", said)
        assert p.returncode == code, ([str(a) for a in args], p.returncode, said[-4000:])
        return said

    project = root / "Harbour"
    run("new", "Harbour", "--template", "coop", "--folder", project)
    run("script", "build", project)

    def census(tier, *more, code=0):
        listed, steps = root / f"{tier}.bin", root / f"{tier}.steps"
        steps.write_text("", encoding="utf-8")
        said = run("play", project, "--offscreen", "--shader-census", "--list-only", "--frames", "3", "--tier", tier, "--shader-requests", root / f"{tier}.txt", "--pipeline-list", listed, *more,
                   code=code, JAGE_PROGRESS_FILE=str(steps))
        forms = [line.split("\t") for line in Path(f"{listed}.forms").read_text(encoding="utf-8").splitlines()]
        compiled = [line.split("\tcompile ")[1] for line in steps.read_text(encoding="utf-8", errors="replace").splitlines() if "\tcompile " in line]
        return said, listed, forms, compiled

    said, listed, forms, before = census("high", "--forms-only", "--pipeline-ceiling", "10", code=1)
    assert "above --pipeline-ceiling 10" in said and not listed.exists() and len(forms) > 10, (said[-2000:], len(forms))
    said, listed, named, compiled = census("high")
    print(f"the names alone: {len(forms)} forms and {len(before)} shaders compiled; the whole census: {len(named)} forms and {len(compiled)} shaders")
    assert (not before or brought["programs"] == 0) and compiled, (brought["line"], before[:5], len(compiled))
    assert all(form in named for form in forms), [form for form in forms if form not in named][:5]
    counts = {}
    for tier in METAL:
        if tier != "high":
            _, listed, named, _ = census(tier)
        counts[tier] = int(re.search(r"(\d+) pipelines", run("rhi-pipelines", listed))[1])
        assert len(named) <= counts[tier], (tier, len(named), counts[tier])
    print("pipelines listed:", counts)
    if '"backend": "metal"' in run("rhi-info", "--json", code=0):
        assert counts == METAL, ("the co-op template lists another count: name the change that asks for it, or keep it off the list", counts, METAL)
