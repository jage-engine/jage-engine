"""Verify the shipped themes in generated projects, from menu to gameplay."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv[1]).resolve()
source = Path(__file__).resolve()
themes = ["base", "sci-fi", "fantasy", "minimal", "pixel", "mobile"]


def run(*args):
    p = subprocess.run([cli, *args], env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if p.returncode:
        raise RuntimeError(p.stdout)
    return p.stdout


with temp_dir("jage-themes") as root:
    env = dict(os.environ, HOME=str(root), JAGE_USER_CACHE_DIR=str(root / "cache"),
               JAGE_USER_DATA_DIR=str(root / "data"), XDG_DATA_HOME=str(root), JAGE_BATCH="1")
    script = root / "input.json"
    script.write_text(json.dumps([{"frame": 14, "key": "Enter"}]), encoding="utf-8")
    project = root / "Northstar"
    run("new", "Northstar", "--folder", project, "--framework")
    manifest = project / "assets/ui/menus/menus.json"
    data = json.loads(manifest.read_text(encoding="utf-8"))
    catalog = json.loads((project / "assets.manifest.json").read_text(encoding="utf-8"))["entries"]
    paths = [entry["path"] for entry in catalog]
    assert data.get("theme") == "ui/themes/base.uss", data.get("theme")
    for folder in ("source", "tests"):
        for path in (project / folder).glob("*.cs"):
            if path.name != "Menus.cs":
                path.unlink()
    (project / "source/Game.cs").write_bytes(source.with_name("ThemeGame.cs").read_bytes())
    colors = set()
    for i, theme in enumerate(themes):
        data["theme"] = f"ui/themes/{theme}.uss"
        assert paths.count(data["theme"]) == 1
        manifest.write_text(json.dumps(data), encoding="utf-8")
        css = (project / "assets" / data["theme"]).read_text(encoding="utf-8")
        height = int(re.search(r"--jage-control: (\d+)px", css)[1])
        size = "390x844" if i % 2 else "1120x672"
        run("menu", "validate", "--project", project, "--locale", "en", "--size", size)
        trace = root / theme
        output = run("play", project, "--headless", "--frames", "26", "--fixed-hz", "60", "--size", size,
                     "--fail-on", "error", "--input", script, "--json", "--", "--trace", trace)
        assert trace.exists(), (theme, output)
        result = trace.read_text(encoding="utf-8")
        assert result.endswith(f" {height} matched"), (theme, height, result)
        colors.add(result.split()[0])
        print(theme, result)
    assert len(colors) == len(themes), colors

    data["theme"] = "ui/themes/missing.uss"
    manifest.write_text(json.dumps(data), encoding="utf-8")
    reject = subprocess.run([cli, "menu", "validate", "--project", project], env=env,
                            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    assert reject.returncode != 0 and data["theme"] in reject.stdout, reject.stdout

    for template in ("game", "2d"):
        plain = root / template
        run("new", "Plain", "--folder", plain, "--template", template)
        assert not (plain / "assets/ui/themes").exists()
