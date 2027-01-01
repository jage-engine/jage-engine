#!/usr/bin/env python3
"""Names every test that failed, with what it said, at the end of the log and on a page: failed_tests.py <build folder>

The page is the file FAILED_TESTS_PAGE names, which full-test.yml collects from its jobs, else the summary page of the run."""
import json
import os
import pathlib
import re
import sys
import xml.etree.ElementTree as xml

# what a test of ours, a test that runs others, an assertion and a script of CMake's say; of any other test its last lines are shown
SAID = re.compile(r"\bFAIL\b|\(Failed\)|failed assertion|CMake Error|: error:")
LINES = 12


def write(page: list[str]) -> None:
    if name := os.environ.get("FAILED_TESTS_PAGE") or os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(name, "a", encoding="utf-8") as file:
            file.write("\n".join(page) + "\n")


def fuzz(job: str, harnesses: list[dict]) -> int:
    """The harnesses that failed and how, without the input that did it, as this log is public."""
    bad = [f"{h['harness']}: {h['result']}" for h in harnesses if h["result"] != "ok"]
    print(*(f"FAILED {line}" for line in bad), sep="\n")
    write([f"### {job}: {len(bad)} failed of {len(harnesses)}", "", *(f"- {line}" for line in bad), ""])
    return 0


def main() -> int:
    build = pathlib.Path(sys.argv[1])
    job = os.environ.get("JOB_NAME") or os.environ.get("GITHUB_JOB", "tests")
    harnesses = build / "fuzz-out/summary.json"
    if harnesses.is_file():
        return fuzz(job, json.loads(harnesses.read_text(encoding="utf-8"))["harnesses"])
    lists = list(build.glob("*/Testing/Temporary/LastTestsFailed.log"))
    if not lists:
        print("no test failed: a step before the tests did, or they were ended from outside")
        return 0
    names = sorted({line.split(":", 1)[1].strip() for file in lists for line in file.read_text(encoding="utf-8").splitlines() if ":" in line})
    results = build / "tests.xml"
    cases = {case.get("name"): case for case in xml.parse(results).iter("testcase")} if results.is_file() else {}
    page = [f"### {job}: {len(names)} failed of {len(cases)}", ""]
    for name in names:
        case = cases.get(name)
        output = ((case.findtext("system-out") or "") if case is not None else "").splitlines()
        told = [line.rstrip()[:400] for line in output if SAID.search(line)][:LINES] or [line.rstrip()[:400] for line in output[-LINES:]]
        why = next((found.get("message") for kind in ("failure", "skipped") if case is not None and (found := case.find(kind)) is not None), "") or "Failed"
        how = f"{why} after {float(case.get('time', 0)):.0f} s" if case is not None else why
        print(f"FAILED {name}: {how}", *(f"    {line}" for line in told), sep="\n")
        page += [f"**{name}**: {how}", "", "~~~text", *told, "~~~", ""]
    write(page)
    return 0


if __name__ == "__main__":
    sys.exit(main())
