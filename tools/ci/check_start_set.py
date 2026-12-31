"""Fails the package job when an installed engine does not bring every shader of a start compiled, on macOS each as a Metal library too (manual 07,
"The shaders an engine brings"). usage: check_start_set.py <share/jage of the install>"""
import json
import pathlib
import sys

share = pathlib.Path(sys.argv[1])
file = share / "compiled-shaders" / "start.json"
if not file.is_file():
    sys.exit(f"the install holds no {file}: the build made no shaders of a start (target jage_start_shaders)")
start = json.loads(file.read_text(encoding="utf-8"))
held = len(list(file.parent.glob("*.bin")))
if not start["programs"] or held < start["programs"]:
    sys.exit(f"the install holds {held} compiled shaders of {start['programs']} a start asks for: {start['line']}")
if start["target"] == "metal" and (start["libraries"] != start["programs"] or not (share / "metal" / "libraries.store").is_file()):
    sys.exit(f"the install holds a Metal library for {start['libraries']} of its {start['programs']} shaders: {start['line']}")
print(start["line"])
