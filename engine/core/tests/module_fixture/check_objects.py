#!/usr/bin/env python3
"""Fails when a build directory holds the engine checkout's absolute path in an object, archive or executable.

usage: check_objects.py <build-dir> <engine-root> [--asan] [--ubsan]
core.module_subproject and core.module_dirs run it over the fixture build (deterministic builds).

--asan: allows AddressSanitizer module names (a source file path ending in NUL).
--ubsan: allows UndefinedBehaviorSanitizer type names of lambdas and unnamed types ("(lambda at /abs/file.cpp:L:C)",
"(unnamed struct at /abs/file.c:L:C)", "(anonymous at /abs/file.c:L:C)").
"""
import re
import os
import sys

# CMake's compiler-id and ShowIncludes probe objects are no build artefacts
PROBE_DIR = re.compile(r"(^|[\\/])CMakeFiles[\\/](ShowIncludes|[0-9]+\.[0-9]+\.[0-9]+[^\\/]*)([\\/]|$)")
OBJECT_SUFFIXES = (".o", ".obj", ".a", ".lib")
EXECUTABLES = ("jage", "jage.exe", "jage_module_fixture_tests", "jage_module_fixture_tests.exe")
SOURCE_SUFFIXES = (b".cpp", b".cc", b".c", b".mm", b".m")


def asan_module_name(data: bytes, at: int) -> bool:
    end = data.find(b"\0", at)
    if end == -1 or end - at > 4096:
        return False
    text = data[at:end]
    return text.endswith(SOURCE_SUFFIXES) and os.path.isfile(os.fsdecode(text))


# Clang names a lambda, an unnamed struct, union, class or enum and an anonymous member by its source location
TYPE_PREFIX = re.compile(rb"\((?:lambda|unnamed (?:struct|union|class|enum)|anonymous(?: (?:struct|union|class|enum))?) at $")
TYPE_TAIL = re.compile(rb"([^\0]+?\.(?:cpp|cc|c|mm|m|hpp|hh|h|inl)):[0-9]+:[0-9]+\)")


def ubsan_type_name(data: bytes, at: int) -> bool:
    if TYPE_PREFIX.search(data[max(0, at - 32):at]) is None:
        return False
    end = data.find(b"\0", at)
    match = TYPE_TAIL.match(data[at:end if end != -1 and end - at <= 4096 else at + 4096])
    return match is not None and os.path.isfile(os.fsdecode(match.group(1)))


def main() -> int:
    args = [a for a in sys.argv[1:] if a not in ("--asan", "--ubsan")]
    asan = "--asan" in sys.argv[1:]
    ubsan = "--ubsan" in sys.argv[1:]
    build_dir, root = args[0], os.path.realpath(args[1])
    needles = {root.encode(), root.replace("\\", "/").encode(), root.replace("/", "\\").encode()}
    scanned = 0
    allowed = 0
    bad = []
    for base, _dirs, names in os.walk(build_dir):
        if PROBE_DIR.search(os.path.relpath(base, build_dir)):
            continue
        for name in names:
            if not (name.endswith(OBJECT_SUFFIXES) or name in EXECUTABLES):
                continue
            path = os.path.join(base, name)
            with open(path, "rb") as f:
                data = f.read()
            scanned += 1
            found = False
            for n in needles:
                at = data.find(n)
                while at != -1 and not found:
                    if (asan and asan_module_name(data, at)) or (ubsan and ubsan_type_name(data, at)):
                        allowed += 1
                    else:
                        found = True
                    at = data.find(n, at + 1)
            if found:
                bad.append(path)
    if scanned == 0:
        print("check_objects: no objects found under", build_dir)
        return 1
    for path in bad:
        print("absolute engine path in", path)
    extra = ""
    if asan:
        extra = f", {allowed} AddressSanitizer module names allowed"
    elif ubsan:
        extra = f", {allowed} UndefinedBehaviorSanitizer type names allowed"
    print(f"check_objects: {scanned} files scanned, {len(bad)} with the engine path{extra}")
    return 1 if bad else 0


sys.exit(main())
