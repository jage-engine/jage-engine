"""Keep owners of by-value ranges explicit and public parameters clear of Windows macros."""
from pathlib import Path
import re
import sys

engine = Path(sys.argv[1]) / "engine"
temporary = re.compile(r"for\s*\([^;]*? : (?:\w+::)*(?:capture|module_files|hash_world|resolve_stairs|"
                       r"read_failed|resolve_quality|inspector_layout|settled_layout|console_rows|project_sprite_settings)"
                       r"\([^;]*?\)\.\w+\s*\)")
parameter = re.compile(r"\b(?:float|double|TerrainRenderer&)\s+(?:near|far)\b")
errors = []
for path in sorted(engine.glob("*/*/**/*.?pp")):
    if path.suffix not in {".cpp", ".hpp"}:
        continue
    public = "include" in path.relative_to(engine).parts
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        code = line.partition("//")[0]
        if "for" in code and temporary.search(code):
            errors.append(f"{path}:{number} name the range owner in the loop initializer")
        if public and parameter.search(code):
            errors.append(f"{path}:{number} use a parameter name clear of the Windows near and far macros")
if errors:
    sys.exit("\n".join(errors))
