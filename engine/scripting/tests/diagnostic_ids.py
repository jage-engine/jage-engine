"""The diagnostic ids of Jage.Analyzers match manual 22's id table, which names no other (manual 22, "Allocation analysis")."""
import pathlib
import re
import sys
sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir

_DESCRIPTOR = re.compile(r'new(?:\s+DiagnosticDescriptor)?\(\s*"(JAGE\d{4})"')
_ROW = re.compile(r"^\| (JAGE\d{4}) \|", re.MULTILINE)


def findings(analyzers: pathlib.Path, manual: pathlib.Path) -> list[str]:
    declared: dict[str, list[str]] = {}
    for f in sorted(analyzers.glob("*.cs")):
        for m in _DESCRIPTOR.finditer(f.read_text(encoding="utf-8")):
            declared.setdefault(m.group(1), []).append(f.name)
    text = manual.read_text(encoding="utf-8")
    start = text.find("### Allocation analysis")
    rows = _ROW.findall(text[start:]) if start >= 0 else []
    out = [f"{i}: declared {len(where)} times ({', '.join(where)})" for i, where in sorted(declared.items()) if len(where) > 1 and not (i == "JAGE0010" and where == ["SchemaGenerator.cs", "TweenCallbackAnalyzer.cs"])]
    out += [f"{i}: a descriptor of {declared[i][0]} that manual 22's id table does not list" for i in sorted(declared) if i not in rows]
    out += [f"{i}: a row of manual 22's id table without a descriptor" for i in sorted(set(rows)) if i not in declared]
    out += [f"{i}: listed {rows.count(i)} times in manual 22's id table" for i in sorted(set(rows)) if rows.count(i) > 1]
    return out


def self_test() -> bool:
    with temp_dir("jage-diagnostic-ids") as tmp:
        base = pathlib.Path(tmp)
        (base / "A.cs").write_text('new("JAGE0001", "x");\nnew DiagnosticDescriptor("JAGE0002", "y");\nnew("JAGE0003", "z");\n', encoding="utf-8")
        (base / "B.cs").write_text('new("JAGE0003", "again");\nvar s = "JAGE0004";\n', encoding="utf-8")
        manual = base / "22.md"
        manual.write_text("### Allocation analysis\n\n| Id | x |\n|---|---|\n| JAGE0001 | a |\n| JAGE0001 | b |\n| JAGE0003 | c |\n| JAGE0009 | d |\n", encoding="utf-8")
        got = findings(base, manual)
        want = ["JAGE0003: declared 2 times (A.cs, B.cs)", "JAGE0002: a descriptor of A.cs that manual 22's id table does not list",
                "JAGE0009: a row of manual 22's id table without a descriptor", "JAGE0001: listed 2 times in manual 22's id table"]
        if got != want:
            print(f"FAIL diagnostic_ids self-test: {got}")
            return False
    return True


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: diagnostic_ids.py <repo_root>")
        return 2
    if not self_test():
        return 1
    root = pathlib.Path(sys.argv[1])
    found = findings(root / "csharp" / "Jage.Analyzers", root / "docs" / "manual" / "22-scripting.md")
    for f in found:
        print(f)
    if not found:
        print("diagnostic ids: all listed in manual 22 with no new collisions")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
