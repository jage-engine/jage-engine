#!/usr/bin/env python3
"""The engine's driver list, engine/rhi/data/android_drivers.json (manual 08, "Driver list"). It reads the tree, so every job runs it.

One line per finding, exit 1:
  - a row without a reason or without a source (a public https URL);
  - a row without an action (deny, allow, class or off), or with a field the player's parser does not know;
  - deny or allow naming another API than vulkan or gles, a class that is no device class, an off name that is no capability;
  - a range that is not an object of "min" and "below", a version that is not one to three dot-separated numbers.
The player's parser (rhi::parse_driver_list) refuses the same rows at start and jage build refuses them in a project's list.
Usage: check_driver_list.py [repository root]; --self-test proves each finding on a list of its own."""
import json
import pathlib
import re
import sys

FIELDS = {"vendor", "device", "brand", "product", "model", "android_api", "vulkan_api", "driver_version", "gl_version",
          "deny", "allow", "class", "off", "reason", "source"}
RANGES = ("android_api", "vulkan_api", "driver_version", "gl_version")
CLASSES = {"vk13-heap", "vk13-bounded", "vk11", "gl32", "gl31", "gl30"}
CAPABILITIES = {"compute", "compute_buffers", "storage_textures", "fragment_storage_textures", "storage_buffers_graphics", "indirect_draws",
                "draw_count", "base_instance", "hdr_targets", "vertex_capture", "texture_gather", "program_binaries", "link_worker", "async_compute",
                "timestamps"}
SOURCE = re.compile(r"^https://\S+$")
VERSION = re.compile(r"^[0-9]+(\.[0-9]+){0,2}$")


def findings(text, name):
    out = []
    try:
        data = json.loads(text)
    except ValueError as e:
        return [f"{name}: not JSON ({e})"]
    rows = data.get("rows") if isinstance(data, dict) else None
    if not isinstance(rows, list):
        return [f"{name}: an object with an array \"rows\""]
    for n, row in enumerate(rows, 1):
        where = f"{name} row {n}"
        if not isinstance(row, dict):
            out.append(f"{where}: a row is an object")
            continue
        for key in sorted(set(row) - FIELDS):
            out.append(f"{where}: unknown field \"{key}\"")
        if not str(row.get("reason", "")).strip():
            out.append(f"{where}: no reason")
        if not SOURCE.match(str(row.get("source", ""))):
            out.append(f"{where}: the source is no https URL")
        if not any(k in row for k in ("deny", "allow", "class", "off")):
            out.append(f"{where}: no action (deny, allow, class or off)")
        for k in ("deny", "allow"):
            if k in row and row[k] not in ("vulkan", "gles"):
                out.append(f"{where}: {k} takes vulkan or gles, not {row[k]!r}")
        if "class" in row and row["class"] not in CLASSES:
            out.append(f"{where}: class {row['class']!r} is no device class")
        if "off" in row:
            if not isinstance(row["off"], list) or not row["off"]:
                out.append(f"{where}: off is a list of capability names")
            else:
                for c in row["off"]:
                    if c not in CAPABILITIES:
                        out.append(f"{where}: off names {c!r}, no capability")
        for k in RANGES:
            if k not in row:
                continue
            r = row[k]
            if not isinstance(r, dict) or not r or set(r) - {"min", "below"}:
                out.append(f"{where}: {k} is an object of \"min\" and \"below\"")
                continue
            for bound, v in r.items():
                if not (isinstance(v, int) and v >= 0) and not (isinstance(v, str) and VERSION.match(v)):
                    out.append(f"{where}: {k}.{bound} {v!r} is no version")
    return out


def self_test():
    good = {"vendor": "0x1010", "vulkan_api": {"below": "1.1.170"}, "deny": "vulkan", "reason": "r", "source": "https://example.org/driver"}
    cases = [
        ({k: v for k, v in good.items() if k != "reason"}, "no reason"),
        ({k: v for k, v in good.items() if k != "source"}, "the source is no https URL"),
        (dict(good, source="a forum post"), "the source is no https URL"),
        (dict(good, source="TICKET-1"), "the source is no https URL"),
        ({k: v for k, v in good.items() if k != "deny"}, "no action"),
        (dict(good, deny="metal"), "deny takes vulkan or gles"),
        (dict(good, **{"class": "vk12"}), "is no device class"),
        (dict(good, off=["magic"]), "no capability"),
        (dict(good, gpu="x"), "unknown field \"gpu\""),
        (dict(good, vulkan_api={"above": "1.1"}), "is an object of \"min\" and \"below\""),
        (dict(good, driver_version={"below": "1.x"}), "is no version"),
    ]
    gl_off = {"device": "Adreno*", "off": ["link_worker", "program_binaries"], "reason": "r", "source": "https://example.org/driver"}
    failed = findings(json.dumps({"rows": [good, gl_off]}), "good") != []
    for row, part in cases:
        got = findings(json.dumps({"rows": [row]}), "case")
        if not any(part in g for g in got):
            print(f"driver list self-test: {row} gave {got}, wanted a line with {part!r}")
            failed = True
    print("driver list self-test: " + ("failed" if failed else f"{len(cases)} findings proven"))
    return 1 if failed else 0


def main(argv):
    if len(argv) == 2 and argv[1] == "--self-test":
        return self_test()
    root = pathlib.Path(argv[1] if len(argv) > 1 else pathlib.Path(__file__).resolve().parents[2])
    path = root / "engine" / "rhi" / "data" / "android_drivers.json"
    out = findings(path.read_text(encoding="utf-8"), "engine/rhi/data/android_drivers.json")
    for line in out:
        print(line)
    if not out:
        print(f"driver list: {len(json.loads(path.read_text(encoding='utf-8'))['rows'])} rows, each with its reason and source")
    return 1 if out else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
