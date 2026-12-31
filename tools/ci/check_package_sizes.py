#!/usr/bin/env python3
"""The size report of the engine packages (manual 01, "Engine parts"): python3 check_package_sizes.py <feed folder>
Reads the feed's index.json and prints the size of the core and of each part of every system in it, with its change against RECORDED, and a warning when one
grew by more than WARN. A size fails nothing. Fails (exit 1) when the feed lists no engine, when a system has a full package and no core, and when an archive's
file is missing or not as long as the index says. Without arguments, as the ctest tools.package_sizes, it checks itself on made feeds."""
import json
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402

MB = 1_000_000
WARN = 5.0  # MB
# MB of the download in the last packages: 04bf979e104 on every system; a warning stays until these are the new sizes
RECORDED = {
    "macos-arm64": {"core": 98.1, "dotnet": 99.6, "player": 103.7, "aot": 37.9, "dxil": 7.3, "fonts-cjk": 12.5, "lld": 13.2},
    "linux-x86_64": {"core": 122.1, "dotnet": 105.9, "player": 66.1, "aot": 39.9, "dxil": 9.0, "fonts-cjk": 12.5},
    "windows-x86_64": {"core": 172.1, "dotnet": 105.9, "player": 125.1, "aot": 41.2, "fonts-cjk": 12.5},
}


def check(feed):
    """(lines, warnings, findings) of a folder feed"""
    index = json.loads((feed / "index.json").read_text(encoding="utf-8"))
    engines = [e for e in index.get("packages", []) if e.get("kind") == "engine"]
    lines, warnings, findings = [], [], []
    if not engines:
        findings.append(f"{feed} lists no engine")
    systems = {}
    for e in engines:
        part = e.get("part", "")
        # the index lists a part under its system and its name, which an engine from before the parts passes over
        system = e["platform"].removesuffix("-" + part) if part else e["platform"]
        systems.setdefault((system, e["commit"]), {})[part] = e
    for (system, commit), parts in sorted(systems.items()):
        if "core" not in parts:
            findings.append(f"{system} {commit}: the feed has no core of this engine, only {', '.join(sorted(p or 'the full package' for p in parts))}")
        for part, e in sorted(parts.items(), key=lambda x: (x[0] == "", x[0] != "core", x[0])):
            file, size = feed / e["file"], e["size"] / MB
            found = file.stat().st_size if file.is_file() else -1
            if found != e["size"]:
                findings.append(f"{e['file']} is {'missing' if found < 0 else str(found) + ' bytes'}, the index says {e['size']} bytes")
            before = RECORDED.get(system, {}).get(part)
            change = "" if not part else "  not recorded" if before is None else f"  {size - before:+.1f} against {before:.1f}"
            lines.append(f"{system:14} {part or 'full package':14} {size:8.1f} MB{change}")
            if before is not None and size - before > WARN:
                warnings.append(f"{system}: {part} grew by {size - before:.1f} MB to {size:.1f}, more than {WARN:.0f}: {e['file']}")
    return lines, warnings, findings


def self_test():
    findings = []
    with temp_dir("package-sizes") as work:
        def made(name, rows, missing=()):
            feed = pathlib.Path(work) / name
            feed.mkdir()
            packages = []
            for part, size, listed in rows:
                file = f"engine-{part or 'full'}.jageexport"
                if part not in missing:
                    with open(feed / file, "wb") as f:
                        f.truncate(size)
                packages.append({"kind": "engine", "platform": "linux-x86_64" + ("-" + part if part else ""), "commit": "0123456789ab", "part": part, "file": file, "size": listed})
            (feed / "index.json").write_text(json.dumps({"packages": packages}), encoding="utf-8")
            return check(feed)

        core = RECORDED["linux-x86_64"]["core"]
        same, grown, more = (int((core + d) * MB) for d in (0, WARN - 1, WARN + 1))
        good = [("core", same, same), ("dotnet", 5, 5), ("", 5, 5)]
        # name, rows, files left out, warnings, findings
        for name, rows, missing, warned, want in (("good", good, (), 0, 0), ("shrunk", [("core", 60 * MB, 60 * MB)], (), 0, 0), ("grown", [("core", grown, grown)], (), 0, 0),
                                                  ("grown-much", [("core", more, more), ("aot", 50 * MB, 50 * MB)], (), 2, 0), ("new-part", good + [("extra", 200 * MB, 200 * MB)], (), 0, 0),
                                                  ("no-core", [("", 5, 5)], (), 0, 1), ("wrong-size", [("core", 6, 5)], (), 0, 1), ("missing", good, ("dotnet",), 0, 1), ("empty", [], (), 0, 1)):
            lines, warnings, got = made(name, rows, missing)
            if len(got) != want or len(warnings) != warned or len(lines) != len(rows):
                findings.append(f"the feed {name} gives {len(lines)} lines, {len(warnings)} warnings and {len(got)} findings, expected {len(rows)}, {warned} and {want}: {warnings + got}")
    return findings


def main():
    if len(sys.argv) > 2:
        print("usage: check_package_sizes.py [<feed folder>]", file=sys.stderr)
        return 2
    if len(sys.argv) == 1:
        findings = self_test()
    else:
        lines, warnings, findings = check(pathlib.Path(sys.argv[1]))
        print("\n".join(lines + [f"warning: package sizes: {w}" for w in warnings]))
    for f in findings:
        print(f"package sizes: {f}", file=sys.stderr)
    if not findings and len(sys.argv) == 1:
        print("package sizes passed: a size is reported and fails nothing, a feed without a core or a file is refused")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
