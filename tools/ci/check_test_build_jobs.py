#!/usr/bin/env python3
"""A test that builds something of its own names its jobs and counts as that many in ctest, and a dependency's recipe names its jobs (manual 01, "Builds inside a test").
Usage: check_test_build_jobs.py <repository root> <build dir> <ctest> | check_test_build_jobs.py --self-test"""
import json
import pathlib
import re
import subprocess
import sys

ROOTS = ("cli", "cmake", "engine", "tests", "tools")
BUILD = re.compile(r"\$\{CMAKE_COMMAND\}\"? --build |\bCOMMAND \"?(?:\S*/)?ninja\"? (?!-t )")
PARALLEL = re.compile(r"--build \S+ --parallel (1|\$\{\w+\}) ")


def script_findings(name, text):
    """the build calls of a CMake script without their jobs, and whether the script takes the test's jobs"""
    lines = [(i, line) for i, line in enumerate(text.splitlines(), 1) if not line.lstrip().startswith("#")]
    findings = [f"{name}:{i}: a build without --parallel ${{jobs}} (jage_test_build_jobs in a test, jage_build_jobs in a dependency's recipe) or --parallel 1" for i, line in lines if BUILD.search(line) and not PARALLEL.search(line)]
    wide = any(m and m.group(1) != "1" for m in (PARALLEL.search(line) for _, line in lines))
    takes = "jage_test_build_jobs(" in text
    if wide and not takes and "jage_build_jobs(" not in text:
        findings.append(f"{name}: its --parallel comes from neither jage_test_build_jobs nor jage_build_jobs")
    return findings, takes


def test_findings(tests, wide):
    """the ctest entries that run a script of `wide` and are not registered with jage_test_builds"""
    findings = []
    for t in tests:
        properties = {p["name"]: p["value"] for p in t.get("properties", [])}
        jobs = [str(v).partition("=set:")[2] for v in properties.get("ENVIRONMENT_MODIFICATION", []) if str(v).startswith("JAGE_TEST_BUILD_JOBS=set:")]
        if any(pathlib.PurePath(w).as_posix() in wide for w in t.get("command", [])) and jobs != [str(properties.get("PROCESSORS", 1))]:
            findings.append(f"{t['name']}: starts a build and is not registered with jage_test_builds({t['name']})")
    return findings


def main(argv):
    if argv[1:] == ["--self-test"]:
        good = 'jage_test_build_jobs(jobs)\nrun(${CMAKE_COMMAND} --build ${B} --parallel ${jobs} --target a)\n'
        entry = {"name": "a.b", "command": ["cmake", "-P", "/r/a.cmake"], "properties": [{"name": "PROCESSORS", "value": 4}, {"name": "ENVIRONMENT_MODIFICATION", "value": ["JAGE_TEST_BUILD_JOBS=set:4"]}]}
        cases = [script_findings("a", good) == ([], True),
                 script_findings("a", 'run(${CMAKE_COMMAND} --build "${b}" --parallel 1 --target noop)\n') == ([], False),
                 len(script_findings("a", "run(${CMAKE_COMMAND} --build ${B} --target a)\n")[0]) == 1,
                 script_findings("a", good.replace("jage_test_build_jobs", "jage_build_jobs")) == ([], False),
                 len(script_findings("a", 'execute_process(COMMAND ninja -C ${B})\n')[0]) == 1,
                 script_findings("a", 'set(ninja "")\nstring(APPEND ninja "${_part}")\nexecute_process(COMMAND ninja -t deps)\n') == ([], False),
                 len(script_findings("a", "set(jobs 30)\n" + good.split("\n", 1)[1])[0]) == 1,
                 test_findings([entry], {"/r/a.cmake"}) == [],
                 len(test_findings([dict(entry, properties=[])], {"/r/a.cmake"})) == 1,
                 len(test_findings([dict(entry, properties=entry["properties"][1:])], {"/r/a.cmake"})) == 1]
        print("check_test_build_jobs self-test:", "ok" if all(cases) else f"FAIL {cases}")
        return 0 if all(cases) else 1
    if len(argv) != 4:
        print(__doc__)
        return 2
    root, findings, wide = pathlib.Path(argv[1]).resolve(), [], set()
    for path in (p for r in ROOTS for p in sorted((root / r).rglob("*.cmake")) if "node_modules" not in p.parts):
        found, takes = script_findings(path.relative_to(root).as_posix(), path.read_text(encoding="utf-8", errors="replace"))
        findings += found
        if takes:
            wide.add(path.as_posix())
    if not wide:
        findings.append("no test script takes jage_test_build_jobs")
    listed = subprocess.run([argv[3], "--show-only=json-v1"], cwd=argv[2], capture_output=True, text=True, encoding="utf-8")
    findings += test_findings(json.loads(listed.stdout)["tests"], wide) if listed.returncode == 0 else [f"ctest --show-only: exit {listed.returncode}: {listed.stderr[-300:]}"]
    for f in findings:
        print(f)
    print(f"check_test_build_jobs: {len(findings)} findings, {len(wide)} scripts")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
