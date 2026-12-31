#!/usr/bin/env python3
"""The shader requests of a built project against a table (manual 28, "The budget of a new project").

Reads the census of <project>/cache/build/state-<platform>.json, counts its requests per shader file and compares the counts with the rows
of the table for the platform: `<platform> <file> <count>`, tab separated, `#` starts a comment. Every difference is a failure that names
the file with both counts, followed by the platform's rows as the build made them. A platform without a row is not held and prints its rows.
Usage: census_budget.py <state file> <table> <platform>. Exit 1 on a difference, 2 when the state holds no census.
       census_budget.py <state file> --count <file> prints the number of requests of one shader file."""
import collections
import json
import sys


def counted(state_path):
    with open(state_path, encoding="utf-8") as f:
        census = json.load(f).get("census")
    if not isinstance(census, dict) or not census.get("requests"):
        return None
    counts = collections.Counter()
    for row in census["requests"]:
        fields = row[2].split("\t")
        counts[fields[1].removeprefix("lib:") if len(fields) > 1 else "(unreadable)"] += 1
    return counts


def pinned(table_path, platform):
    rows = {}
    with open(table_path, encoding="utf-8") as f:
        for line in f:
            parts = line.split("#")[0].split()
            if len(parts) == 3 and parts[0] == platform:
                rows[parts[1]] = int(parts[2])
    return rows


def main(argv):
    if len(argv) != 4:
        print(__doc__, file=sys.stderr)
        return 64
    state_path, table_path, platform = argv[1:]
    counts = counted(state_path)
    if counts is None:
        print(f"census_budget: {state_path} holds no census with requests")
        return 2
    if table_path == "--count":
        print(counts.get(platform, 0))
        return 0
    rows = pinned(table_path, platform)
    made = "".join(f"{platform}\t{name}\t{counts[name]}\n" for name in sorted(counts))
    total = sum(counts.values())
    if not rows:
        print(f"census_budget: {table_path} has no row for {platform}, so its {total} requests are not held:\n{made}", end="")
        return 0
    differences = [f"{name}: {counts.get(name, 0)} requests, the table says {rows.get(name, 0)}"
                   for name in sorted(set(counts) | set(rows)) if counts.get(name, 0) != rows.get(name, 0)]
    if not differences:
        print(f"census_budget: {total} requests in {len(counts)} files, as the table says for {platform}")
        return 0
    print(f"census_budget: the first build of the project asks for other shaders than {table_path} says for {platform} ({total} requests, "
          f"the table {sum(rows.values())}):\n  " + "\n  ".join(differences))
    print(f"When the change is meant, these are the platform's rows (manual 28 names what a request costs):\n{made}", end="")
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
