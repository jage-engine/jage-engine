#!/usr/bin/env python3
"""Floating-point policy gate (manual 02 "Floating point").

Every target the tree compiles, third-party code included, is STRICT or RELAXED (cmake/JageFloatingPoint.cmake). STRICT is the
default and compiles without fast-math and without fused multiply-add contraction; RELAXED targets, listed in
JAGE_FP_RELAXED_TARGETS, contract within an expression (-ffp-contract=on) and are tested against tolerances. Code whose result
enters a built artefact or a result pinned across machines (class A: tools/gates/fp_sources.txt and the wrapped strict headers)
takes its transcendental functions from jage::core::detmath; random numbers come from core::Rng in every engine, cli and tools
source. The gate fails when
  1. JAGE_FP_RELAXED_TARGETS or JAGE_FP_RELAXED_HEADERS differs from its table in manual 02, a row has no reason, or an entry does
     not exist in the tree,
  2. with a build directory: a translation unit of compile_commands.json lacks the flags of its target's class (fp_classes.tsv,
     which the configure writes) or carries a flag of the never-list or -march=native; in an x86-64 desktop build (JAGE_CPU_FLOOR)
     any unit lacks the x86-64-v3 flag, or the CPU floor's check (cpu_floor.c) carries it or lacks the plain x86-64 flag,
  3. a CMake file, preset, workflow or source switches fast-math or contraction on (-ffp-contract=fast or fast-honor-pragmas
     anywhere, -ffp-contract=on outside the policy file and in STRICT units), a contract(fast), contract(on), STDC FP_CONTRACT ON (#pragma or _Pragma) or
     reassociate(on) pragma stands anywhere but at block scope in a .cpp of RELAXED targets only, or float_control(precise, off) or a reciprocal
     pragma stands anywhere,
  4. a strict public header (the include directory of a STRICT target, less JAGE_FP_RELAXED_HEADERS) with float code lacks
     JAGE_FP_STRICT_BEGIN at file scope after its last #include and JAGE_FP_STRICT_END as its last line, or a STRICT source or
     strict header includes a listed relaxed header; with a build directory the same pair holds for a private header with float
     code that STRICT and RELAXED units both reach through quoted includes; the wrapped headers are scanned as class A,
  5. a path of fp_sources.txt is not a file of a STRICT target or a directory whose sources all belong to STRICT targets,
  6. with a build directory, for world writes inside a step in a RELAXED source outside its tests: a JAGE_SYSTEM declares writes
     of a component that docs/api/components.md does not list or whose registration lacks b.presentation(); the body of a system
     the source attaches (a .main or .each lambda or function and what it calls in that source) writes such a component or one
     the gate cannot name; or an ABI provider (the block that calls scripting::provide, its fill function, the functions it
     stores into the table and what they call in that source) takes write access to a component (World::set or add, a non-const
     get<T>, set_in_place, a command buffer's set or add); code a step reaches through another source is not followed,
  7. with a build directory, for derivation keys: a call of a DerivationCache function (derive, write, write_remote, read, has,
     touch, path_of), derive_impostor or impostor_derivation_key in a RELAXED source outside its tests passes a key built in its function
     (see key_built: a hasher, a helper, an indexed assignment, an out-parameter) from a function that does not call relaxed_key;
     such a source is scanned as class A and holds no reassociate(on) or contract(fast) block,
  - a CMake file that fetches a dependency (jage_fetch_archive, jage_download) on any platform or preset has no row in
    manual 02 "Third-party code", or the targets of that table differ from JAGE_FP_THIRD_PARTY_TARGETS,
  - a class A source calls a platform transcendental (std::sin, sinf, ::pow, ...) or an implementation-defined numeric facility
    (std::lerp, std::reduce, std::complex, long double, hardware reciprocal and reciprocal square root estimates, vDSP, vForce,
    simd's fast and precise math),
  - any C or C++ file below engine, cli or tools, tests included, uses a standard-library random facility (#include
    <random>, an engine such as std::mt19937, std::seed_seq, a distribution, std::shuffle, std::sample, std::random_device,
    rand, srand), whose algorithms or seeds each standard library chooses,
  - a shader listed there does not declare JAGE_PRECISE_FLOAT, or a shader that declares it (or a module it imports)
    calls an intrinsic whose precision the shading languages leave open,
  - an allow line of tools/gates/fp_allow.txt has no reason or matches nothing.
Each finding names file and line.

usage: fp_policy.py [build-dir]      check the tree, and the build when a directory is given
       fp_policy.py --self-test      prove that the gate flags each class of finding
Exit 1 on any finding."""
import json, os, pathlib, re, shlex, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "ci"))
from test_temp import temp_dir  # noqa: E402

POLICY_FILE = "cmake/JageFloatingPoint.cmake"
SOURCES_FILE = "tools/gates/fp_sources.txt"
ALLOW_FILE = "tools/gates/fp_allow.txt"
MANUAL = "docs/manual/02-core.md"
PRECISE_MARKER = "#define JAGE_PRECISE_FLOAT 1"
# the never-list of manual 02: fails in every file and every unit
NEVER = re.compile(
    r"(?<!no)-ffast-math|-Ofast|/fp:fast|-ffp-model=(?:fast|aggressive)|-ffp-contract=fast|-funsafe-math-optimizations|"
    r"(?<!no-)-ffinite-math-only|(?<!no-)-fassociative-math|(?<!no-)-freciprocal-math|-fno-signed-zeros|-fapprox-func|"
    r"-fno-honor-nans|-fno-honor-infinities|-fdenormal-fp-math(?:-f32)?=(?!ieee(?:,ieee)?(?:\s|$))")
# contraction within an expression: the RELAXED flags, set by the policy file alone
CONTRACT_ON = re.compile(r"-ffp-contract=on\b|/fp:contract\b")
# pragmas: a fast path that a RELAXED .cpp may open at block scope, and two that no file may use
FAST_PRAGMA = re.compile(r"\bclang\s+fp\s+(?:contract\s*\(\s*(?:fast|on)|reassociate\s*\(\s*on)\s*\)|\bfp_contract\s*\(\s*on\s*\)|\bSTDC\s+FP_CONTRACT\s+ON\b")
NEVER_PRAGMA = re.compile(r"float_control\s*\(\s*precise\s*,\s*off|\bclang\s+fp\s+reciprocal\s*\(\s*on")
RELAXED_LIST = "JAGE_FP_RELAXED_TARGETS"
RELAXED_HEADERS = "JAGE_FP_RELAXED_HEADERS"
LAYOUT_ENTRY = "<layout>_exe"
CLASSES_FILE = "fp_classes.tsv"
STRICT_FLAGS = ("-ffp-contract=off", "-fno-fast-math", "-fno-finite-math-only")
RELAXED_FLAGS = ("-fno-fast-math", "-ffp-contract=on", "-fno-finite-math-only", "-fno-math-errno", "-DJAGE_FP_RELAXED=1")
CL_RELAXED_FLAGS = ("/fp:precise", "-DJAGE_FP_RELAXED=1")
TARGET_DIR = re.compile(r"CMakeFiles[/\\]([^/\\]+)\.dir[/\\]")
INCLUDE_DIR = re.compile(r"target_include_directories\(\s*([\w-]+)\s+(?:SYSTEM\s+)?(?:PUBLIC|INTERFACE)\s+(?:\$\{CMAKE_CURRENT_SOURCE_DIR\}/)?((?:[\w-]+/)*include)\b")
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')
FLOAT_TOKEN = re.compile(r"\b(?:float|double)\b")
HEADER_SUFFIXES = {".hpp", ".h", ".inl"}
WRAPPED = [0]  # the strict headers with float code that carry the pair, printed by main
INSPECTED = {"systems": 0, "attached": 0, "providers": 0, "cache calls": 0}  # items 6 and 7 on a build, printed by main
NAMES = (r"(?:sin|cos|tan|asin|acos|atan|atan2|sinh|cosh|tanh|asinh|acosh|atanh|exp|exp2|expm1|log|log2|log10|log1p|pow|cbrt|"
         r"hypot|erf|erfc|tgamma|lgamma)[fl]?")
# std::sin (called or named), __builtin_sin(, ::sin( and a bare sin( after an operator, a bracket, a comma, return or at the
# start of a line; never dm::sin( or a member .sin( or ->sin(
LIBM = re.compile(rf"\bstd::{NAMES}\b|\b__builtin_{NAMES}\s*\(|(?<![\w:])::{NAMES}\s*\(|"
                  rf"(?:^|[=(,+\-*/?{{!|<\[]|&&|\breturn\b|(?<![:\w]):(?!:))\s*{NAMES}\s*\(")
FACILITY = re.compile(
    r"\bstd::(?:lerp|reduce|transform_reduce|polar|complex|execution)\b|\blong\s+double\b|"
    r"\b_mm\d*_(?:mask_|maskz_)?(?:rsqrt|rcp)\w*|\bvrsqrte\w*|\bvrecpe\w*|\b__builtin_ia32_(?:rsqrt|rcp)\w*|\bvDSP_\w+|"
    r"\bvv(?:sin|cos|tan|exp|log|pow|sqrt|rsqrt|rec|atan|asin|acos|sincos|div|cbrt)\w*\s*\(|"
    r"\bsimd_(?:fast_|precise_)?(?:rsqrt|recip|normalize|length|distance|sin|cos|tan|exp|log|pow)\w*\s*\(|\bsimd::(?:fast|precise)::")
# std:: (spaces allowed, ranges:: and experimental:: too), the engine names bare, the C library's generators called bare or as
# ::name(, random( only as a call after an operator, a bracket or return (never a member, a namespaced name or a declaration)
RANDOM = re.compile(
    r"\bstd\s*::\s*(?:(?:ranges|experimental)\s*::\s*)?(?:\w+_distribution|generate_canonical|shuffle|random_shuffle|sample|random_device|"
    r"\w+_engine|seed_seq|rand|srand|randint|philox4x(?:32|64))\b|\b(?:mt19937(?:_64)?|minstd_rand0?|ranlux\w*|knuth_b)\b|"
    r"(?<![\w:.>])(?:::\s*)?(?:s?rand|rand_r|[dlm]rand48|arc4random\w*)\s*\(|(?:^|[=(,!?{};+\-/%<|\[]|&&|\breturn)\s*(?:::\s*)?random\s*\(|"
    r"^\s*#\s*include\s*<random>")
RANDOM_ROOTS = ("engine", "cli", "tools")
RANDOM_HINT = re.compile(r"rand|shuffle|sample|mt19937|minstd|ranlux|knuth_b|_engine|seed_seq|_distribution|generate_canonical|philox")  # a file without any is clean
RANDOM_SUFFIXES = {".cpp", ".hpp", ".h", ".c", ".mm", ".inl", ".inc"}
RANDOM_MESSAGE = 'a standard-library random facility: use core::Rng (manual 02, "Random numbers")'
SHADER_OPEN = re.compile(
    r"(?<![\w.])(?:sin|cos|tan|asin|acos|atan|atan2|sinh|cosh|tanh|sincos|pow|exp|exp2|exp10|log|log2|log10|rsqrt|rcp|sqrt|"
    r"normalize|length|distance|smoothstep|fma|mad|frexp|ldexp)\s*\(")
IMPORT = re.compile(r"^\s*(?:__)?import\s+([\w.]+)\s*;")
SCANNED_SUFFIXES = {".cmake", ".txt", ".json", ".yml", ".yaml", ".cpp", ".hpp", ".h", ".c", ".mm", ".inl"}
CODE_SUFFIXES = {".cpp", ".hpp", ".h", ".c", ".mm", ".inl"}
COMPILED_SUFFIXES = {".cpp", ".cc", ".cxx", ".c", ".mm", ".m"}
# the x86-64-v3 floor (cmake/JageCpuFloor.cmake): every unit but the check, which compiles for plain x86-64
V3 = re.compile(r"(?:^|\s)(?:-march=x86-64-v3|/clang:-march=x86-64-v3|/arch:AVX2)(?:\s|$)")
BASELINE = re.compile(r"(?:^|\s)(?:-march=x86-64|/clang:-march=x86-64|/arch:SSE2)(?:\s|$)")
NATIVE = re.compile(r"(?:^|\s)(?:/clang:)?-m(?:arch|tune|cpu)=native(?:\s|$)")
CPU_CHECK = "cpu_floor.c"
STRING = re.compile(r'"(?:\\.|[^"\\])*"')


def cmake_list(root, name):
    text = (root / POLICY_FILE).read_text(encoding="utf-8")
    m = re.search(rf"set\(\s*{name}\b(.*?)\)", text, re.S)
    return m.group(1).split() if m else []




def tree_files(root):
    """Files of the checkout without build, .git, .claude and any git worktree or repository nested in it."""
    for folder, dirs, names in os.walk(root):
        here = pathlib.Path(folder)
        dirs[:] = sorted(d for d in dirs if not (here == root and d in ("build", ".git", ".claude")) and not (here / d / ".git").exists())
        for name in sorted(names):
            yield here / name


def cmake_files(root):
    for p in tree_files(root):
        if p.name == "CMakeLists.txt" or (p.suffix == ".cmake" and p.parent == root / "cmake"):
            yield p


def defined_targets(root):
    names = set()
    for p in cmake_files(root):
        names.update(re.findall(r"add_(?:library|executable)\(\s*([A-Za-z0-9_]+)", p.read_text(encoding="utf-8")))
    return names


def class_tables(root):
    """{first column: (line, reason)} of the two tables of manual 02 "Floating point" whose header names the RELAXED targets or headers."""
    targets, headers, current = {}, {}, None
    if not (root / MANUAL).exists():
        return targets, headers
    section = False
    for n, line in enumerate((root / MANUAL).read_text(encoding="utf-8").splitlines(), 1):
        if line.startswith("#"):
            section = line.strip() == "## Floating point" or (section and line.startswith("###"))
            current = None
            continue
        if not section or not line.startswith("|"):
            current = None if not line.startswith("|") else current
            continue
        cells = [c.strip() for c in line.strip().strip("|").split("|")]
        if cells[0] == "RELAXED target":
            current = targets
        elif cells[0] == "RELAXED header":
            current = headers
        elif current is not None and cells[0].startswith("`"):
            for name in re.findall(r"`([^`]+)`", cells[0].split("(")[0]):
                if name in current:
                    current[name] = (n, "duplicate")
                else:
                    current[name] = (n, cells[1] if len(cells) > 1 else "")
    return targets, headers


def check_classes(root):
    """Item 1: the RELAXED lists equal their tables in manual 02, and every entry exists."""
    out = []
    relaxed, headers = cmake_list(root, RELAXED_LIST), cmake_list(root, RELAXED_HEADERS)
    if not relaxed:
        out.append(f"{POLICY_FILE}: {RELAXED_LIST} is empty or missing")
    table_targets, table_headers = class_tables(root)
    for listed, table, what in ((relaxed, table_targets, RELAXED_LIST), (headers, table_headers, RELAXED_HEADERS)):
        for name in sorted(set(n for n in listed if listed.count(n) > 1)):
            out.append(f"{POLICY_FILE}: {what} names {name} twice")
        for name in sorted(set(listed) - set(table)):
            out.append(f"{POLICY_FILE}: {what} names {name}, which the table in {MANUAL}, \"Floating point\", lacks")
        for name, (n, reason) in sorted(table.items()):
            if name not in listed:
                out.append(f"{MANUAL}:{n}: {name} is in the table but not in {what} of {POLICY_FILE}")
            elif reason == "duplicate":
                out.append(f"{MANUAL}:{n}: {name} has two rows")
            elif not reason:
                out.append(f"{MANUAL}:{n}: {name} has no reason")
    defined = defined_targets(root)
    layout = any("JAGE_FP_PLAYER_LAYOUT" in p.read_text(encoding="utf-8") for p in cmake_files(root))
    named = " ".join(p.read_text(encoding="utf-8") for p in cmake_files(root) if p.relative_to(root).as_posix() != POLICY_FILE)
    for name in relaxed:
        listed_in_loop = re.search(rf"\bforeach\([^)]*\bIN\s+ITEMS\b[^)]*\b{re.escape(name)}\b", named) is not None
        if (name == LAYOUT_ENTRY and not layout) or (name != LAYOUT_ENTRY and name not in defined and not listed_in_loop):
            out.append(f"{POLICY_FILE}: {RELAXED_LIST} names {name}, which no CMakeLists.txt defines")
    for name in headers:
        if not list(root.glob(f"engine/**/include/jage/{name}")):
            out.append(f"{POLICY_FILE}: {RELAXED_HEADERS} names {name}, which no include/jage/ folder below engine/ holds")
    return out


def include_dirs(root):
    """{include directory: set of targets that declare it PUBLIC or INTERFACE} of the engine's CMakeLists.txt."""
    owners = {}
    for p in sorted((root / "engine").rglob("CMakeLists.txt")) if (root / "engine").exists() else []:
        for m in INCLUDE_DIR.finditer(p.read_text(encoding="utf-8")):
            if (p.parent / m.group(2)).is_dir():
                owners.setdefault(p.parent / m.group(2), set()).add(m.group(1))
    return owners


def strict_headers(root):
    """Item 4: the public headers in the include directory of a STRICT target, less JAGE_FP_RELAXED_HEADERS (rel paths)."""
    relaxed, listed = set(cmake_list(root, RELAXED_LIST)), set(cmake_list(root, RELAXED_HEADERS))
    found = []
    for folder, targets in include_dirs(root).items():
        if not targets - relaxed:
            continue
        for h in sorted(folder.rglob("*")):
            if h.suffix in HEADER_SUFFIXES and h.relative_to(folder).as_posix().removeprefix("jage/") not in listed:
                found.append(h.relative_to(root).as_posix())
    return found


def listed_header_includes(root):
    """The include spellings of the listed relaxed headers."""
    return {f"jage/{h}" for h in cmake_list(root, RELAXED_HEADERS)}


def scopes(lines):
    """For each line, True when it stands inside a function or other block (a brace that no namespace or extern "C" opened)."""
    stack, text, out = [], "", []
    for code in code_lines(lines):
        out.append(any(stack))
        for ch in code:
            if ch == "{":
                stack.append(not re.search(r'\b(?:namespace\b[\w:\s]*|extern\s*""\s*)$', text))
                text = ""
            elif ch == "}":
                if stack:
                    stack.pop()
                text = ""
            elif ch == ";":
                text = ""
            else:
                text += ch
        text += " "
    return out


def check_pair(root, rel, what, out, allowed, excluded):
    """The pair in one header with float code, and the class A scan of it; True when it carries the pair or needs none."""
    lines = (root / rel).read_text(encoding="utf-8", errors="replace").splitlines()
    code = list(code_lines(lines))
    if not any(FLOAT_TOKEN.search(c) for c in code):
        return False
    last_include = max((i for i, c in enumerate(code) if INCLUDE.match(c)), default=-1)
    inside = scopes(lines)
    begin = [i for i, c in enumerate(code) if re.match(r"^\s*JAGE_FP_STRICT_BEGIN\s*$", c)]
    tail = [i for i, c in enumerate(code) if c.strip()]
    if len(tail) > 1 and re.match(r"^\s*#\s*endif\b", code[tail[-1]]) and any(re.match(r"^\s*#\s*ifndef\b", c) for c in code):
        tail.pop()
    wrapped = False
    if len(begin) != 1 or begin[0] < last_include or inside[begin[0]]:
        out.append(f"{rel}:{max(last_include, 0) + 1}: {what} with float code carries JAGE_FP_STRICT_BEGIN once, at file scope after its last #include")
    elif not tail or code[tail[-1]].strip() != "JAGE_FP_STRICT_END":
        out.append(f"{rel}:{len(lines)}: {what} with float code ends with JAGE_FP_STRICT_END")
    else:
        wrapped = True
    if rel not in excluded:
        for n, line in enumerate(lines, 1):
            c = code_of(line)
            if (LIBM.search(c) or FACILITY.search(c)) and not allowed(rel, line):
                kind = "a platform transcendental, use core::detmath" if LIBM.search(c) else "an implementation-defined numeric facility"
                out.append(f"{rel}:{n}: {kind} in {what} (class A): {line.strip()[:100]}")
    return wrapped


def excluded_sources(root):
    return {text[1:] for _, text, _ in reasoned_lines(root, SOURCES_FILE) if text.startswith("!")}


def check_strict_headers(root, out, allowed):
    """Item 4 on the tree: the pair in every strict header with float code, no listed relaxed header included, class A scan."""
    wrapped = 0
    includes = listed_header_includes(root)
    excluded = excluded_sources(root)
    for rel in strict_headers(root):
        for n, line in enumerate((root / rel).read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            m = INCLUDE.match(line)
            if m and m.group(1) in includes:
                out.append(f"{rel}:{n}: a strict header includes the relaxed header {m.group(1)} ({RELAXED_HEADERS})")
        wrapped += check_pair(root, rel, "a strict header", out, allowed, excluded)
    return wrapped


def private_headers_reached(root, units, include_paths):
    """{unit: headers} below engine, tools, cli or tests and outside an include/ directory that the unit reaches through quoted
    includes (its own folder first, then its -I folders), followed recursively."""
    reached, local = {}, {}
    real_root = root.resolve()

    def quoted(rel, dirs):
        key = (rel, dirs)
        if key not in local:
            found = []
            path = root / rel
            for line in path.read_text(encoding="utf-8", errors="replace").splitlines() if path.is_file() else []:
                m = re.match(r'^\s*#\s*include\s*"([^"]+)"', line)
                if not m:
                    continue
                for base in (path.parent,) + tuple(root / d for d in dirs):
                    target = base / m.group(1)
                    if target.is_file():
                        try:
                            found.append(target.resolve().relative_to(real_root).as_posix())
                        except ValueError:
                            pass
                        break
            local[key] = found
        return local[key]

    for rel in units:
        dirs = tuple(sorted(include_paths.get(rel, ())))
        seen, pending = set(), list(quoted(rel, dirs))
        while pending:
            h = pending.pop()
            if h in seen or "/include/" in f"/{h}" or pathlib.PurePath(h).suffix not in HEADER_SUFFIXES or h.split("/", 1)[0] not in ("engine", "tools", "cli", "tests"):
                continue
            seen.add(h)
            pending += quoted(h, dirs)
        reached[rel] = seen
    return reached


def shared_private_headers(root, units, include_paths, reached=None):
    """{rel: classes} of the private headers that units of both classes reach."""
    classes = {}
    for rel, headers in (reached if reached is not None else private_headers_reached(root, units, include_paths)).items():
        for h in headers:
            classes.setdefault(h, set()).update(units[rel])
    return {h: c for h, c in classes.items() if c == {"STRICT", "RELAXED"}}


def pragma_sites(root):
    """(rel, line, finding or None) of every contraction or reassociation pragma; None marks one that only a RELAXED .cpp may hold."""
    sites = []
    for p in tree_files(root):
        rel = p.relative_to(root)
        if p.suffix not in CODE_SUFFIXES or rel.parts[0] == "docs":
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        if "pragma" not in text.lower():
            continue
        lines = text.splitlines()
        inside = scopes(lines)
        for n, (line, code) in enumerate(zip(lines, code_lines(lines)), 1):
            raw = line.split("//")[0]
            if "pragma" not in code.lower():
                continue
            if NEVER_PRAGMA.search(raw):
                sites.append((rel.as_posix(), n, "float_control(precise, off) or a reciprocal pragma"))
            elif FAST_PRAGMA.search(raw):
                ok = p.suffix in (".cpp", ".mm") and inside[n - 1]
                sites.append((rel.as_posix(), n, None if ok else "a contraction or reassociation pragma outside a function of a RELAXED .cpp"))
    return sites


def reasoned_lines(root, rel):
    """(line number, text, reason) of each line of a list file; the reason follows ' -- '."""
    path = root / rel
    if not path.exists():
        return []
    rows = []
    for n, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        text, _, reason = line.partition(" -- ")
        rows.append((n, text.strip(), reason.strip()))
    return rows


def class_a_sources(root, out):
    """The C and C++ files and the shaders of the list, and the files it leaves out."""
    include, exclude, shaders = [], {}, []
    for n, text, reason in reasoned_lines(root, SOURCES_FILE):
        if text.startswith("!"):
            if not reason:
                out.append(f"{SOURCES_FILE}:{n}: a file left out of class A needs ' -- <reason>'")
            exclude[text[1:]] = n
        elif text.endswith(".slang"):
            shaders.append((n, text))
        else:
            include.append((n, text))
    files = []
    for n, entry in include:
        target = root / entry
        if not target.exists():
            out.append(f"{SOURCES_FILE}:{n}: {entry} does not exist")
            continue
        found = [target] if target.is_file() else sorted(p for p in target.rglob("*") if p.is_file())
        for p in found:
            rel = p.relative_to(root).as_posix()
            if p.suffix in CODE_SUFFIXES and "/tests/" not in f"/{rel}" and rel not in exclude:
                files.append(rel)
    for rel, n in exclude.items():
        if not (root / rel).exists():
            out.append(f"{SOURCES_FILE}:{n}: {rel} does not exist")
    for n, rel in shaders:
        if not (root / rel).exists():
            out.append(f"{SOURCES_FILE}:{n}: {rel} does not exist")
    return sorted(set(files)), [rel for _, rel in shaders if (root / rel).exists()]


def code_of(line):
    return STRING.sub('""', line).split("//")[0]


def code_lines(lines):
    """Each line without its strings, line comments and block comments, which may span lines."""
    inside = False
    for line in lines:
        rest, code = line, ""
        while rest:
            if inside:
                end = rest.find("*/")
                if end < 0:
                    break
                rest, inside = rest[end + 2:], False
                continue
            rest = STRING.sub('""', rest)
            opening, comment = rest.find("/*"), rest.find("//")
            if comment >= 0 and (opening < 0 or comment < opening):
                code += rest[:comment]
                break
            if opening < 0:
                code += rest
                break
            code, rest, inside = code + rest[:opening] + " ", rest[opening + 2:], True
        yield code


def shader_closure(root, rel):
    """A shader and the library modules it imports, found beside it or under engine/shaders/library."""
    library = root / "engine/shaders/library"
    seen, pending = [], [root / rel]
    while pending:
        p = pending.pop()
        if p in seen or not p.exists():
            continue
        seen.append(p)
        for line in p.read_text(encoding="utf-8", errors="replace").splitlines():
            m = IMPORT.match(line)
            if not m:
                continue
            name = m.group(1).replace(".", "/") + ".slang"
            near = p.parent / name
            found = sorted(library.rglob(name)) if library.exists() and not near.exists() else []
            pending.append(found[0] if found else near)
    return seen


FETCH = re.compile(r"^\s*(jage_fetch_archive|jage_download)\s*\(", re.I | re.M)
FETCH_HELPERS = ("cmake/JageDownload.cmake", "tools/ci/")


def third_party_table(root):
    """{module: (line, set of target names, decision)} from the table of manual 02 "Third-party code"; names in parentheses are examples."""
    rows = {}
    if not (root / MANUAL).exists():
        return rows
    inside = False
    for n, line in enumerate((root / MANUAL).read_text(encoding="utf-8").splitlines(), 1):
        if line.startswith("#"):
            inside = line.strip() == "### Third-party code"
            continue
        cells = [c.strip() for c in line.strip().strip("|").split("|")] if inside and line.startswith("|") else []
        if len(cells) < 4 or not cells[0].startswith("`"):
            continue
        module = re.match(r"`([^`]+)`", cells[0]).group(1)
        rows[module] = (n, set(re.findall(r"`([^`]+)`", re.sub(r"\([^)]*\)", "", cells[1]))), cells[3])
    return rows


def check_third_party(root):
    """Every CMake file that fetches a dependency has a row; the rows' targets equal JAGE_FP_THIRD_PARTY_TARGETS."""
    out = []
    rows = third_party_table(root)
    for p in tree_files(root):
        rel = p.relative_to(root).as_posix()
        if (p.name == "CMakeLists.txt" or p.suffix == ".cmake") and not rel.startswith(FETCH_HELPERS):
            m = FETCH.search(p.read_text(encoding="utf-8", errors="replace"))
            if m and rel not in rows:
                n = p.read_text(encoding="utf-8", errors="replace").count("\n", 0, m.start()) + 1
                out.append(f"{rel}:{n}: fetches a dependency without a row in {MANUAL}, \"Third-party code\": add the module, the targets it builds "
                           f"from source (none if prebuilt or headers), the presets and whether its results reach an artefact")
    listed = set(cmake_list(root, "JAGE_FP_THIRD_PARTY_TARGETS"))
    tabled = set()
    for module, (n, names, decision) in rows.items():
        tabled |= names
        if names and not decision:
            out.append(f"{MANUAL}:{n}: the row of {module} builds {', '.join(sorted(names))} and says nothing of where its results go")
        for name in sorted(names - listed):
            out.append(f"{MANUAL}:{n}: third-party target {name} is not in JAGE_FP_THIRD_PARTY_TARGETS of {POLICY_FILE}")
    for name in sorted(listed - tabled):
        out.append(f"{POLICY_FILE}: third-party target {name} has no row in {MANUAL}, \"Third-party code\"")
    return out


def check_tree(root):
    out = check_classes(root)
    out += check_third_party(root)
    allow = reasoned_lines(root, ALLOW_FILE)
    used = set()
    for n, text, reason in allow:
        if not reason:
            out.append(f"{ALLOW_FILE}:{n}: an allow line needs ' -- <reason>'")

    def allowed(rel, line):
        for n, text, _ in allow:
            path, _, snippet = text.partition(" ")
            if path == rel and snippet and snippet in line:
                used.add(n)
                return True
        return False

    for p in tree_files(root):
        rel = p.relative_to(root)
        random_scan = p.suffix in RANDOM_SUFFIXES and rel.parts[0] in RANDOM_ROOTS
        if (p.suffix not in SCANNED_SUFFIXES and not random_scan) or rel.parts[0] == "docs" or p.name == "fp_policy.py" or rel.as_posix() == POLICY_FILE:
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        random_scan = random_scan and RANDOM_HINT.search(text) is not None
        lines = text.splitlines()
        for n, (line, code) in enumerate(zip(lines, code_lines(lines) if random_scan else lines), 1):
            if NEVER.search(line) or (CONTRACT_ON.search(line) and p.suffix not in CODE_SUFFIXES):
                out.append(f"{rel}:{n}: fast-math or contraction switched on: {line.strip()[:100]}")
            if random_scan and RANDOM.search(code) and not allowed(rel.as_posix(), line):
                out.append(f"{rel.as_posix()}:{n}: {RANDOM_MESSAGE}")
    for rel, n, finding in pragma_sites(root):
        if finding:
            out.append(f"{rel}:{n}: {finding}")
    WRAPPED[0] = check_strict_headers(root, out, allowed)
    files, shaders = class_a_sources(root, out)
    for rel in files:
        for n, line in enumerate((root / rel).read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            code = code_of(line)
            if (LIBM.search(code) or FACILITY.search(code)) and not allowed(rel, line):
                what = "a platform transcendental, use core::detmath" if LIBM.search(code) else "an implementation-defined numeric facility"
                out.append(f"{rel}:{n}: {what} in a class A source: {line.strip()[:100]}")
    precise = set(shaders)
    for p in tree_files(root):
        if p.suffix == ".slang" and PRECISE_MARKER in p.read_text(encoding="utf-8", errors="replace"):
            precise.add(p.relative_to(root).as_posix())
    for rel in shaders:
        if PRECISE_MARKER not in (root / rel).read_text(encoding="utf-8", errors="replace"):
            out.append(f"{rel}:1: compared with the CPU or pinned across backends, so it declares {PRECISE_MARKER}")
    for rel in sorted(precise):
        for p in shader_closure(root, rel):
            prel = p.relative_to(root).as_posix()
            for n, line in enumerate(p.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
                if SHADER_OPEN.search(code_of(line)) and not allowed(prel, line):
                    out.append(f"{prel}:{n}: an intrinsic of open precision in a precise shader ({rel}): {line.strip()[:100]}")
    LEFT_TO_BUILD.clear()
    for n, text, _ in allow:
        path = text.partition(" ")[0]
        if n not in used and (root / path).is_file() and STEP_OR_KEY_FILE.search((root / path).read_text(encoding="utf-8", errors="replace")):
            LEFT_TO_BUILD.add(n)
        elif n not in used:
            out.append(f"{ALLOW_FILE}:{n}: matches no finding: {text[:100]}")
    return out


def cpu_floor(build):
    cache = build / "CMakeCache.txt"
    return cache.exists() and "JAGE_CPU_FLOOR:INTERNAL=ON" in cache.read_text(encoding="utf-8", errors="replace")


def read_classes(build, out):
    """{target: class} that the configure wrote beside compile_commands.json."""
    path = build / CLASSES_FILE
    if not path.exists():
        out.append(f"{path}: not found (configure with the engine's CMake, cmake/JageFloatingPoint.cmake writes it)")
        return {}
    rows = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        cells = line.split("\t")
        if len(cells) >= 2 and not line.startswith("#"):
            rows[cells[0]] = cells[1]
    return rows


def unit_target(entry, args):
    """The CMake target a compile_commands.json entry belongs to, from its object path."""
    output = entry.get("output") or ""
    for i, a in enumerate(args):
        if a == "-o" and i + 1 < len(args):
            output = output or args[i + 1]
        elif a.startswith(("/Fo", "-Fo")):
            output = output or a[3:]
    m = TARGET_DIR.search(output)
    return m.group(1) if m else None


def flags_of(args):
    """The arguments with clang-cl's /clang: prefix dropped and /D spelt -D."""
    return [a[7:] if a.startswith("/clang:") else "-D" + a[2:] if a.startswith("/D") else a for a in args]


def check_unit(file, cls, args, cl_exe, out):
    """Item 2 and the flag half of item 3 for one unit."""
    flags = flags_of(args)
    line = " ".join(flags)
    contract = [a for a in flags if a.startswith("-ffp-contract=")]
    if cls == "RELAXED":
        want = CL_RELAXED_FLAGS if cl_exe else RELAXED_FLAGS
        missing = [f for f in want if f not in flags]
        if missing:
            out.append(f"{file}: a RELAXED unit without {' '.join(missing)}")
        elif cl_exe and "/fp:contract" in flags:
            out.append(f"{file}: a cl.exe RELAXED unit with /fp:contract, which cl.exe does not apply alike (manual 02, \"Floating point\")")
        elif not cl_exe and (contract[-1] != "-ffp-contract=on" or flags.index("-fno-fast-math") > flags.index(contract[-1])):
            out.append(f"{file}: a RELAXED unit whose last contraction flag is not -ffp-contract=on after -fno-fast-math")
    else:
        if not (cl_exe and "/fp:precise" in flags) and (not contract or contract[-1] != "-ffp-contract=off"):
            out.append(f"{file}: compiled without the STRICT floating-point policy (-ffp-contract=off)")
        if CONTRACT_ON.search(line) or "-DJAGE_FP_RELAXED=1" in flags:
            out.append(f"{file}: a STRICT unit compiled with a RELAXED flag (-ffp-contract=on, /fp:contract or JAGE_FP_RELAXED)")
    if NEVER.search(line):
        out.append(f"{file}: compiled with a fast-math flag")


def check_build(root, build):
    out = []
    cc = build / "compile_commands.json"
    if not cc.exists():
        return [f"{cc}: compile_commands.json not found (configure with CMAKE_EXPORT_COMPILE_COMMANDS=ON)"]
    classes = read_classes(build, out)
    seen = 0
    floor = cpu_floor(build)
    units, include_paths = {}, {}
    for entry in json.loads(cc.read_text(encoding="utf-8")):
        file = pathlib.Path(entry["file"])
        if file.suffix not in COMPILED_SUFFIXES:
            continue
        args = entry.get("arguments") or shlex.split(entry["command"])
        seen += 1
        line = " ".join(args)
        cl_exe = pathlib.PurePath(args[0].replace("\\", "/")).name.lower() == "cl.exe"
        target = unit_target(entry, args)
        cls = classes.get(target) if target else None
        if classes and cls is None:
            out.append(f"{file}: its target {target or '(unknown)'} has no floating-point class in {CLASSES_FILE}")
        check_unit(file, cls or "STRICT", args, cl_exe, out)
        if NATIVE.search(line):
            out.append(f"{file}: compiled for the build machine's CPU (-march=native)")
        if floor:
            v3 = V3.search(line) is not None
            if file.name == CPU_CHECK and (v3 or not BASELINE.search(line)):
                out.append(f"{file}: the CPU floor's check is not compiled for plain x86-64 alone (cmake/JageCpuFloor.cmake)")
            elif file.name != CPU_CHECK and not v3:
                out.append(f"{file}: compiled without the x86-64-v3 floor (cmake/JageCpuFloor.cmake)")
        try:
            rel = file.resolve().relative_to(root.resolve()).as_posix()
        except ValueError:
            continue
        units.setdefault(rel, set()).add(cls or "STRICT")
        for i, a in enumerate(args):
            folder = a[2:] if a.startswith(("-I", "/I")) and len(a) > 2 else args[i + 1] if a in ("-I", "/I", "-isystem") and i + 1 < len(args) else None
            if folder:
                try:
                    include_paths.setdefault(rel, set()).add((pathlib.Path(entry["directory"]) / folder).resolve().relative_to(root.resolve()).as_posix())
                except ValueError:
                    pass
    if not seen:
        out.append(f"{cc}: no translation unit")
    out += check_build_sources(root, units, include_paths)
    return out


COMPONENTS_DOC = "docs/api/components.md"
SYSTEM_WRITES = re.compile(r"\bwrites\s*<([^;]*?)>\s*\(\s*\)")
SCHEMA_SITE = re.compile(r"\bJAGE_(?:SCHEMA_IMPL|COMPONENT_IMPL|COMPONENT)\s*\(\s*(\w+)")
PRESENTATION = re.compile(r"\bb\s*\.\s*presentation\s*\(\s*\)")
ATTACHED = re.compile(r"\.\s*(?:main|each)\s*=\s*(?:&\s*(?:\w+::)*(\w+)\s*;|(?!(?:true|false|nullptr)\b)(\w+)\s*;|(?=\[))")
TYPED_WRITE = re.compile(r"(?:get|set|add)\s*<\s*([\w:]+)\s*>|type_id\s*<\s*([\w:]+)\s*>")
PROVIDE = re.compile(r"\bprovide\s*\(\s*&\s*([\w:]+)\s*\)")
# World::set and add, a non-const get<T>, set_in_place, and a command buffer's set and add
STEP_WRITE = re.compile(r"(?:\.|->)\s*(?:template\s+)?(?:(?:set|add)\s*(?:<[^;()]*>)?\s*\(|get\s*<|set_in_place\s*\()")
CALLED = re.compile(r"&\s*(?:\w+::)*(\w+)|\b(\w+)\s*(?:<[^;(){}]*>)?\s*\((?!\s*std::memory_order)")  # x.load(std::memory_order_...) reads an atomic
CACHE_NAME = re.compile(r"\bDerivationCache\b\s*(?:const\s*)?(?:[&*]\s*|>\s*)?(\w+)|\b(\w+)\s*=\s*[^;=]*\bderivations\s*\(\s*\)\s*;")
SOURCE_HASH_CALL = r"\b(?:derive_impostor|impostor_derivation_key)\s*\("
RELAXED_KEY = re.compile(r"\brelaxed_key\s*\(")
STEP_OR_KEY_FILE = re.compile(r"\bJAGE_SYSTEM\b|\bprovide\s*\(\s*&|\bDerivationCache\b|\bderivations\s*\(\s*\)|" + SOURCE_HASH_CALL)
KEY_PRAGMA = re.compile(r"\bclang\s+fp\s+(?:contract\s*\(\s*fast|reassociate\s*\(\s*on)\s*\)")
LEFT_TO_BUILD = set()  # allow lines in sources of items 6 and 7, which only a build directory decides
HEAD_CALL = re.compile(r"[!(\s]*(?:\w+::)*(\w+)\s*(?:<[^;(){}]*>)?\s*\(")
FREE_CALL = re.compile(r"(?<![.\w>:])(?:\w+::)*(\w+)\s*(?:<[^;(){}]*>)?\s*\(")
COPY_CALLS = {"move", "static_cast", "const_cast", "reinterpret_cast"}
NOT_NAMES = {"if", "for", "while", "switch", "return", "sizeof", "decltype", "alignas", "alignof", "defined", "__attribute__", "static_assert"}


def functions(lines):
    """(first, last, name) of each outermost function body or brace initializer by 0-based line; namespace, extern "C", class,
    struct, union and enum bodies are entered, preprocessor lines skipped."""
    stack, text, out = [], "", []
    for i, code in enumerate(code_lines(lines)):
        if code.lstrip().startswith("#"):
            continue
        for ch in code:
            if ch == "{":
                body = not re.search(r'\b(?:namespace\b[\w:\s]*|extern\s*""\s*|(?:class|struct|union|enum)\b[^(){};=]*)$', text)
                if body and not any(stack):
                    names = [n for n in re.findall(r"(~?\w+)\s*\(", text) if n not in NOT_NAMES]
                    words = re.findall(r"\w+", text)
                    out.append([i, i, names[0] if names else (words[-1] if words else "")])
                stack.append(body)
                text = ""
            elif ch == "}":
                if stack and stack.pop() and not any(stack) and out:
                    out[-1][1] = i
                text = ""
            elif ch == ";":
                text = ""
            else:
                text += ch
        text += " "
    return [tuple(f) for f in out]


def presentation_components(root):
    """The components whose registration calls b.presentation(); components.md prints that flag only inside the type's doc."""
    found = set()
    for p in tree_files(root):
        rel = p.relative_to(root).as_posix()
        if p.suffix not in CODE_SUFFIXES or not rel.startswith("engine/") or "/tests/" in rel:
            continue
        text = p.read_text(encoding="utf-8", errors="replace")
        if "presentation" not in text or not SCHEMA_SITE.search(text):
            continue
        lines = text.splitlines()
        code = list(code_lines(lines))
        for first, last, _ in functions(lines):
            sites = SCHEMA_SITE.findall(" ".join(code[max(first - 2, 0):first + 1]))
            if sites and PRESENTATION.search(" ".join(code[first:last + 1])):
                found.add(sites[-1])
    return found


def relaxed_sources(root, units):
    return sorted(r for r, c in units.items() if "RELAXED" in c and (root / r).is_file())


def component_kinds(root):
    doc = root / COMPONENTS_DOC
    listed = set(re.findall(r"^## (\w+)\s*$", doc.read_text(encoding="utf-8"), re.M)) if doc.exists() else set()
    return listed, presentation_components(root)


def block_end(code, n, start):
    """The line of the brace that closes the first block opened at or after column start of line n."""
    depth, opened = 0, False
    for i in range(n, len(code)):
        for ch in code[i][start if i == n else 0:]:
            if ch in "{}":
                depth += 1 if ch == "{" else -1
                opened = True
                if depth == 0:
                    return i
        if not opened and ";" in code[i][start if i == n else 0:]:
            return i
    return len(code) - 1


def reached(code, by_name, ranges, seeds):
    """(first, last, name) of the ranges and of the functions of the source that the seeds and the code reached from them call."""
    inspected = list(ranges)
    seen, pending = set(), list(seeds)
    while pending:
        fn = pending.pop()
        if fn in seen:
            continue
        seen.add(fn)
        for b in by_name.get(fn, []):
            inspected.append(b)
            pending += [w for w in {x or y for x, y in CALLED.findall(" ".join(code[b[0]:b[1] + 1]))} if w in by_name and w not in seen]
    return sorted(set(inspected))


def check_steps(root, units, allowed):
    """Item 6: the world writes inside a step that RELAXED sources outside their tests hold: the writes a JAGE_SYSTEM declares, the
    bodies of the systems a source attaches (a .main or .each lambda or function, and what it calls in that source), and the code
    of an ABI provider (the registration, the fill function, the functions it stores into the table and what they call there)."""
    out, kinds = [], None
    for rel in relaxed_sources(root, units):
        if "/tests/" in f"/{rel}":
            continue
        text = (root / rel).read_text(encoding="utf-8", errors="replace")
        if "JAGE_SYSTEM" not in text and not PROVIDE.search(text) and not ATTACHED.search(text):
            continue
        lines = text.splitlines()
        code = list(code_lines(lines))
        blocks = functions(lines)
        for first, last, name in blocks:
            if name != "JAGE_SYSTEM":
                continue
            INSPECTED["systems"] += 1
            if kinds is None:
                kinds = component_kinds(root)
            for m in SYSTEM_WRITES.finditer(" ".join(code[first:last + 1])):
                for arg in m.group(1).split(","):
                    t = (re.findall(r"\w+", arg) or [""])[-1]
                    if t not in kinds[1] or t not in kinds[0]:
                        out.append(f"{rel}:{first + 1}: a system of a RELAXED source writes {t}, which {COMPONENTS_DOC} does not list as a presentation component")
        by_name = {}
        for b in blocks:
            by_name.setdefault(b[2], []).append(b)
        for n, c in enumerate(code):
            m = ATTACHED.search(c)
            if not m:
                continue
            INSPECTED["attached"] += 1
            if kinds is None:
                kinds = component_kinds(root)
            if m.group(1) or m.group(2):
                ranges, seeds = [], [m.group(1) or m.group(2)]
            else:
                end = block_end(code, n, m.end())
                ranges, seeds = [(n, end, "its lambda")], list({x or y for x, y in CALLED.findall(" ".join(code[n:end + 1]))})
            for first, last, fn in reached(code, by_name, ranges, seeds):
                for i in range(first, last + 1):
                    if not STEP_WRITE.search(code[i]) or allowed(rel, lines[i]):
                        continue
                    types = [(re.findall(r"\w+", x or y) or [""])[-1] for x, y in TYPED_WRITE.findall(code[i])]
                    for t in [t for t in types if t not in kinds[1] or t not in kinds[0]] if types else ["a component the gate cannot name"]:
                        out.append(f"{rel}:{i + 1}: the system a RELAXED source attaches at line {n + 1} writes {t}, not a presentation component, in {fn}: {lines[i].strip()[:80]}")
        for n, c in enumerate(code):
            m = PROVIDE.search(c)
            if not m:
                continue
            INSPECTED["providers"] += 1
            for first, last, fn in reached(code, by_name, [b for b in blocks if b[0] <= n <= b[1]], [m.group(1).split("::")[-1]]):
                for i in range(first, last + 1):
                    if STEP_WRITE.search(code[i]) and not allowed(rel, lines[i]):
                        out.append(f"{rel}:{i + 1}: the RELAXED ABI provider of line {n + 1} takes write access to a component in {fn}: {lines[i].strip()[:100]}")
    return out


def cache_calls(code):
    """A pattern of the calls item 7 inspects in one source: a DerivationCache function on derivations() or on a name the source
    declares as a cache, derive_impostor and impostor_derivation_key."""
    names = {a or b for a, b in CACHE_NAME.findall("\n".join(code))} - {""}
    receiver = r"\bderivations\s*\(\s*\)" + (r"|\b(?:" + "|".join(sorted(names)) + r")\b" if names else "")
    return re.compile(rf"(?:{receiver})\s*(?:\.|->)\s*(?:derive|write|write_remote|read|has|touch|path_of)\s*\(|{SOURCE_HASH_CALL}")


def call_arguments(code, i, start):
    text = " ".join(code[i:i + 8])
    j, depth = text.find("(", start), 0
    for k in range(j, len(text)):
        depth += {"(": 1, ")": -1}.get(text[k], 0)
        if depth == 0:
            return text[j + 1:k]
    return text[j + 1:]


def split_arguments(text):
    parts, depth, cur = [], 0, ""
    for ch in text:
        depth += {"(": 1, "[": 1, "{": 1, ")": -1, "]": -1, "}": -1}.get(ch, 0)
        if ch == "," and depth == 0:
            parts.append(cur)
            cur = ""
        else:
            cur += ch
    return parts + [cur]


def key_built(before, key, salting, depth=0):
    """True when the key is built in its function, read in `before`, the function's text up to the call: a hasher's finish(),
    sha256( or a free function (a helper) heads the key expression or the nearest preceding definition of its name (an assignment,
    an indexed assignment, an initialiser, a range-for), plain copies followed, or a free function took the name, declared without a value, as
    a whole argument (an out-parameter); a helper of the same source that calls relaxed_key salts. A parameter, a member or
    element of one, the result of a member call (a lookup) and a choice between keys (a ternary) are received keys."""
    key = key.strip()
    if re.search(r"\.\s*finish\s*\(|\bsha256\s*\(", key):
        return True
    head = HEAD_CALL.match(key)
    if head and head.group(1) in COPY_CALLS:
        return depth <= 3 and key_built(before, call_arguments([key], 0, head.end() - 1), salting, depth + 1)
    if head:
        return head.group(1) not in salting and head.group(1) not in NOT_NAMES
    m = re.fullmatch(r"[(*&\s]*([A-Za-z_]\w*)[\w\s.\[\]>)-]*", key)
    if depth > 3 or not m:
        return False
    name = m.group(1)
    defs = list(re.finditer(rf"\b{name}\s*(?:\[[^\]]*\])?\s*=(?!=)\s*([^;]*)|\b(?:Sha256|auto)\s*&?\s*{name}\s*[({{]([^;]*)|"
                            rf"\b{name}\s*:(?!:)\s*([^;)]*)", before))
    declared = list(re.finditer(rf"\b[\w:<>]+\s+{name}\s*(?:\{{\s*\}})?\s*;", before))
    if declared and (not defs or declared[-1].start() > defs[-1].start()):
        for call in FREE_CALL.finditer(before, declared[-1].end()):
            if call.group(1) not in salting and call.group(1) not in NOT_NAMES and any(
                    re.fullmatch(rf"\s*&?\s*{name}\s*", a) for a in split_arguments(call_arguments([before], 0, call.end() - 1))):
                return True
        return False
    return bool(defs) and key_built(before[:defs[-1].start()], next(g for g in defs[-1].groups() if g is not None), salting, depth + 1)


def check_derivations(root, units, allowed):
    """Item 7: a RELAXED source that calls the derivation cache; tests are left out, their caches live in their temporary folders."""
    out = []
    for rel in relaxed_sources(root, units):
        if "/tests/" in f"/{rel}":
            continue
        text = (root / rel).read_text(encoding="utf-8", errors="replace")
        if "DerivationCache" not in text and "derivations()" not in text and not re.search(SOURCE_HASH_CALL, text):
            continue
        lines = text.splitlines()
        code = list(code_lines(lines))
        call = cache_calls(code)
        sites = [(i, m) for i, c in enumerate(code) for m in [call.search(c)] if m]
        if not sites:
            continue
        blocks = functions(lines)
        salting = {f[2] for f in blocks if any(RELAXED_KEY.search(c) for c in code[f[0]:f[1] + 1])} | {"relaxed_key"}
        INSPECTED["cache calls"] += len(sites)
        for i, m in sites:
            b = next((b for b in blocks if b[0] <= i <= b[1]), (i, i, ""))
            body = " ".join(code[b[0]:b[1] + 1])
            before = " ".join(code[b[0]:i] + [code[i][:m.start()]])
            arguments = split_arguments(call_arguments(code, i, m.end() - 1))
            key = arguments[2 if "derive_impostor" in m.group(0) and len(arguments) > 2 else 0]
            if not RELAXED_KEY.search(body) and key_built(before, key, salting) and not allowed(rel, lines[i]):
                out.append(f"{rel}:{i + 1}: a key built in a RELAXED source reaches the derivation cache in a function without relaxed_key: {lines[i].strip()[:100]}")
        for i, (line, c) in enumerate(zip(lines, code)):
            if (LIBM.search(c) or FACILITY.search(c)) and not allowed(rel, line):
                what = "a platform transcendental, use core::detmath" if LIBM.search(c) else "an implementation-defined numeric facility"
                out.append(f"{rel}:{i + 1}: {what} in a RELAXED source that calls the derivation cache (class A): {line.strip()[:100]}")
            if "pragma" in c and KEY_PRAGMA.search(line.split("//")[0]):
                out.append(f"{rel}:{i + 1}: a contraction or reassociation block in a RELAXED source that calls the derivation cache")
    return out


def check_build_sources(root, units, include_paths=None):
    """Items 3, 4 and 5 where the class of a source decides: {rel: set of classes of the targets that compile it}."""
    out = []
    strict_only = {rel for rel, c in units.items() if c == {"STRICT"}}
    for rel, n, finding in pragma_sites(root):
        if finding is None and units.get(rel, {"STRICT"}) != {"RELAXED"}:
            out.append(f"{rel}:{n}: a contraction or reassociation pragma in a source that a STRICT target compiles")
    allow = reasoned_lines(root, ALLOW_FILE)
    used = set()

    def allowed(path, line):
        for n, text, _ in allow:
            if text.partition(" ")[0] == path and text.partition(" ")[2] and text.partition(" ")[2] in line:
                used.add(n)
                return True
        return False

    out += check_steps(root, units, allowed)
    out += check_derivations(root, units, allowed)
    for n, text, _ in allow:
        if n in LEFT_TO_BUILD and n not in used:
            out.append(f"{ALLOW_FILE}:{n}: matches no finding: {text[:100]}")
    excluded = excluded_sources(root)
    reached = private_headers_reached(root, units, include_paths or {})
    for rel in sorted(shared_private_headers(root, units, include_paths or {}, reached)):
        check_pair(root, rel, "a private header that STRICT and RELAXED sources include", out,
                   lambda path, line: any(text.partition(" ")[0] == path and text.partition(" ")[2] and text.partition(" ")[2] in line for _, text, _ in allow), excluded)
    includes = listed_header_includes(root)
    for rel in sorted(rel for rel, c in units.items() if "STRICT" in c and (root / rel).is_file()):
        for at in [rel] + sorted(reached.get(rel, ())):
            for n, line in enumerate((root / at).read_text(encoding="utf-8", errors="replace").splitlines(), 1):
                m = INCLUDE.match(line)
                if m and m.group(1) in includes:
                    where = f"{rel}:{n}" if at == rel else f"{rel} through the private header {at}:{n}"
                    out.append(f"{where}: a source of a STRICT target includes the relaxed header {m.group(1)} ({RELAXED_HEADERS})")
    listed = {f"{h}" for h in cmake_list(root, RELAXED_HEADERS)}
    strict = set(strict_headers(root))

    def relaxed_header(rel):
        return "/include/jage/" in rel and rel.split("/include/jage/", 1)[1] in listed

    for n, entry, _ in reasoned_lines(root, SOURCES_FILE):
        if entry.startswith("!") or entry.endswith(".slang") or not (root / entry).exists():
            continue
        if (root / entry).is_dir():
            inner = sorted(rel for rel in units if rel.startswith(entry) and "/tests/" not in f"/{rel}")
            mixed = [rel for rel in inner if rel not in strict_only]
            mixed += sorted(p.relative_to(root).as_posix() for p in (root / entry).rglob("*") if relaxed_header(p.relative_to(root).as_posix()))
            if mixed:
                out.append(f"{SOURCES_FILE}:{n}: the directory {entry} holds {mixed[0]}, which is not STRICT: name the files of its STRICT target")
        elif pathlib.PurePath(entry).suffix in COMPILED_SUFFIXES:
            if entry in units and entry not in strict_only:
                out.append(f"{SOURCES_FILE}:{n}: {entry} is compiled by a RELAXED target")
        elif relaxed_header(entry) or ("/include/" in entry and entry not in strict):
            out.append(f"{SOURCES_FILE}:{n}: {entry} is not a strict header")
    return out


def self_test():
    ok = True
    with temp_dir("fp-policy") as tmp:
        root = pathlib.Path(tmp)
        (root / "cmake").mkdir()
        (root / "docs/manual").mkdir(parents=True)
        (root / "tools/gates").mkdir(parents=True)
        (root / "engine/core/src").mkdir(parents=True)
        (root / "engine/ui/src").mkdir(parents=True)
        (root / "engine/shaders/library/renderer").mkdir(parents=True)
        (root / "engine/ui/include/jage/ui").mkdir(parents=True)
        (root / "engine/core/include/jage/core").mkdir(parents=True)
        (root / "engine/csg/include/jage/csg").mkdir(parents=True)
        (root / "engine/csg/src").mkdir(parents=True)
        policy = "set(JAGE_FP_RELAXED_TARGETS\n    jage_ui jage_csg_render)\nset(JAGE_FP_RELAXED_HEADERS csg/render.hpp)\nset(JAGE_FP_THIRD_PARTY_TARGETS opus)\n"
        (root / POLICY_FILE).write_text(policy, encoding="utf-8")
        classes = ("## Floating point\n\n| RELAXED target | Reason |\n|---|---|\n| `jage_ui` | UI layout |\n| `jage_csg_render` | CSG drawing |\n\n"
                   "| RELAXED header | Included by |\n|---|---|\n| `csg/render.hpp` | `jage_csg_render` |\n\n")
        table = classes + "### Third-party code\n\n| Module | Targets | Presets | Decision |\n|---|---|---|---|\n| `cmake/JageOpus.cmake` | `opus` (its `opus-x`) | all | audio clips |\n"
        (root / MANUAL).write_text(table, encoding="utf-8")
        (root / "cmake/JageOpus.cmake").write_text('jage_fetch_archive("Opus 1" "u" "a" SHA256 x "d" "p")\n', encoding="utf-8")
        core_cmake = "add_library(jage_core STATIC src/a.cpp)\ntarget_include_directories(jage_core PUBLIC include)\n"
        (root / "engine/core/CMakeLists.txt").write_text(core_cmake, encoding="utf-8")
        (root / "engine/ui/CMakeLists.txt").write_text("add_library(jage_ui STATIC src/u.cpp)\ntarget_include_directories(jage_ui PUBLIC include)\n", encoding="utf-8")
        (root / "engine/csg/CMakeLists.txt").write_text("add_library(jage_csg STATIC src/csg.cpp)\ntarget_include_directories(jage_csg PUBLIC include)\n"
                                                       "add_library(jage_csg_render STATIC src/render.cpp)\n", encoding="utf-8")
        (root / "engine/core/src/a.cpp").write_text("int a;\n", encoding="utf-8")
        (root / "engine/ui/src/u.cpp").write_text("float f(float a) { return std::sin(a); }\n", encoding="utf-8")
        (root / "engine/csg/src/csg.cpp").write_text("int c;\n", encoding="utf-8")
        (root / "engine/csg/src/render.cpp").write_text('#include "jage/csg/render.hpp"\n', encoding="utf-8")
        (root / "engine/csg/include/jage/csg/render.hpp").write_text("#pragma once\ninline float r(float a, float b, float c) { return a * b + c; }\n", encoding="utf-8")
        (root / "engine/ui/include/jage/ui/u.hpp").write_text("#pragma once\ninline float u(float a) { return a * 2.0f; }\n", encoding="utf-8")
        wrapped = ('#pragma once\n#include <cstdint>\n#include "jage/core/fp_strict.hpp"\nJAGE_FP_STRICT_BEGIN\nnamespace jage::core {\n'
                   "inline float v(float a, float b, float c) { return a * b + c; }\n}  // namespace jage::core\nJAGE_FP_STRICT_END\n")
        (root / "engine/core/include/jage/core/v.hpp").write_text(wrapped, encoding="utf-8")
        (root / SOURCES_FILE).write_text("engine/core/\n", encoding="utf-8")
        build = root / "build"
        build.mkdir()
        (build / CLASSES_FILE).write_text("# target\tclass\tin the server closure\njage_core\tSTRICT\t1\njage_csg\tSTRICT\t1\njage_ui\tRELAXED\t0\n"
                                          "jage_csg_render\tRELAXED\t0\n", encoding="utf-8")
        relaxed_flags = "-O2 -fno-fast-math -ffp-contract=on -fno-finite-math-only -fno-math-errno -DJAGE_FP_RELAXED=1"

        def write(rel, text):
            (root / rel).write_text(text, encoding="utf-8")

        def owner(file):
            return {"engine/ui/src/u.cpp": "jage_ui", "engine/csg/src/render.cpp": "jage_csg_render", "engine/csg/src/csg.cpp": "jage_csg"}.get(file, "jage_core")

        def cc(flags, file="engine/core/src/a.cpp", target=None, compiler="/usr/bin/clang++", more=()):
            rows = []
            for f, fl in ((file, flags),) + tuple(more):
                obj = f"engine/x/CMakeFiles/{target or owner(f)}.dir/{f}.o"
                rows.append({"directory": str(build), "file": str(root / f), "command": f"{compiler} {fl} -o {obj} -c {root / f}", "output": obj})
            (build / "compile_commands.json").write_text(json.dumps(rows), encoding="utf-8")

        def expect(label, findings, want, where=None):
            nonlocal ok
            if bool(findings) != want or (where and not any(where in f for f in findings)):
                ok = False
                print(f"self-test failed: {label}: findings={findings}")

        cc("-O2 -ffp-contract=off")
        expect("a compliant tree and build pass, libm outside class A included", check_tree(root) + check_build(root, build), False)
        cc("-O2")
        expect("a target without the policy is flagged", check_build(root, build), True)
        cc("-O2", "engine/ui/src/u.cpp")
        expect("any translation unit without the policy is flagged, not only simulation code", check_build(root, build), True)
        cc("-O2 -ffp-contract=off -ffast-math")
        expect("a fast-math compile is flagged", check_build(root, build), True)
        cc("-O2 -ffp-contract=off -march=native")
        expect("a compile for the build machine's CPU is flagged", check_build(root, build), True, "-march=native")
        (build / "CMakeCache.txt").write_text("JAGE_CPU_FLOOR:INTERNAL=ON\n", encoding="utf-8")
        cc("-O2 -ffp-contract=off -march=x86-64-v3")
        expect("an x86-64 desktop unit with the floor passes", check_build(root, build), False)
        cc("-O2 -ffp-contract=off")
        expect("an x86-64 desktop unit without the floor is flagged", check_build(root, build), True, "x86-64-v3 floor")
        cc("-O2 -ffp-contract=off -march=x86-64", "engine/platform/src/cpu_floor/cpu_floor.c")
        expect("the check compiled for plain x86-64 passes", check_build(root, build), False)
        cc("-O2 -ffp-contract=off -march=x86-64 -march=x86-64-v3", "engine/platform/src/cpu_floor/cpu_floor.c")
        expect("the check compiled with the floor is flagged", check_build(root, build), True, "plain x86-64")
        (build / "CMakeCache.txt").write_text("JAGE_CPU_FLOOR:INTERNAL=OFF\n", encoding="utf-8")
        cc("-O2 -ffp-contract=off")
        expect("a build without the floor (arm64) needs no flag", check_build(root, build), False)
        write("engine/core/CMakeLists.txt", "add_library(jage_core STATIC src/a.cpp)\ntarget_compile_options(jage_core PRIVATE -Ofast)\n")
        expect("fast-math in a CMake file is flagged", check_tree(root), True)
        write("engine/core/CMakeLists.txt", core_cmake)
        write("engine/ui/CMakeLists.txt", "add_library(jage_other STATIC src/u.cpp)\n")
        expect("a listed RELAXED target the tree lacks is flagged", check_tree(root), True, "jage_ui, which no CMakeLists.txt defines")
        write("engine/ui/CMakeLists.txt", "add_library(jage_ui STATIC src/u.cpp)\ntarget_include_directories(jage_ui PUBLIC include)\n")
        write(MANUAL, "nothing\n")
        expect("a third-party target without a row in the manual is flagged", check_tree(root), True, f"{POLICY_FILE}: third-party target opus")
        write(MANUAL, table)
        write("cmake/JageNew.cmake", "if(LINUX)\n    jage_fetch_archive(\"New 1\" \"u\" \"a\" SHA256 x \"d\" \"p\")\nendif()\n")
        expect("a module fetching a dependency on one platform only without a row is flagged", check_tree(root), True, "cmake/JageNew.cmake:2:")
        os.remove(root / "cmake/JageNew.cmake")
        write(MANUAL, table + "| `cmake/JageJolt.cmake` | `jage_jolt` | all | physics |\n")
        expect("a table target missing from JAGE_FP_THIRD_PARTY_TARGETS is flagged", check_tree(root), True, "jage_jolt is not in JAGE_FP_THIRD_PARTY_TARGETS")
        write(MANUAL, table)
        expect("the table and the list agree", check_tree(root), False)
        for nested in (".claude/worktrees/x", "other"):
            (root / nested).mkdir(parents=True)
            (root / nested / "CMakeLists.txt").write_text("add_compile_options(-Ofast)\n", encoding="utf-8")
        (root / "other/.git").write_text("gitdir: elsewhere\n", encoding="utf-8")
        expect("a worktree nested in the checkout is left alone", check_tree(root), False)
        write("engine/core/src/a.cpp", "double f(double a) { return dm::pow(10.0, a) + std::sqrt(a) + dm::sin(a) + x.log(a) + p->exp(a); }\nconst Log& log() const;\n")
        expect("detmath, sqrt, members and declarations in a class A source pass", check_tree(root), False)
        for bad in ("float f(float a) {\n  return std::pow(10.0f, a);\n}\n", "float f(float a) { return 1 + powf(a, 2); }\n", "double f(double a) { return ::exp(a); }\n",
                    "double f(double a) { return a > 0 ? log(a) : 0; }\n"):
            write("engine/core/src/a.cpp", bad)
            expect(f"libm in a class A source is flagged with file and line: {bad.strip()[:30]}", check_tree(root), True, "engine/core/src/a.cpp:")
        write("engine/core/src/a.cpp", "float f(float a) {\n  return std::pow(10.0f, a);\n}\n")
        expect("the finding names the line", check_tree(root), True, "engine/core/src/a.cpp:2:")
        for bad in ("double f(double a) {\n    return a +\nsin(a); }\n", "bool f(double a) { return 0.5 < cos(a) && exp(a) > 1; }\n", "void f(V& v) { std::transform(v.begin(), v.end(), v.begin(), std::exp); }\n",
                    "double f(double a) { return __builtin_sin(a); }\n", "double f(double a) { const char* u = \"http://x\"; return std::sin(a); }\n", "double f(double* a) { return a[0] + w[sinf(a[1]) > 0]; }\n"):
            write("engine/core/src/a.cpp", bad)
            expect(f"libm the first patterns missed is flagged: {bad.strip()[:40]}", check_tree(root), True, "engine/core/src/a.cpp:")
        write("engine/core/src/a.cpp", "std::vector<Vec3> tan(n), bit(n);\nstd::span<const Record> log() const noexcept;\n")
        expect("a vector named tan and a member function named log pass", check_tree(root), False)
        for bad in ("std::uniform_real_distribution<float> d;\n", "void f(R& r) { std::shuffle(v.begin(), v.end(), r); }\n", "long double x;\n", "__m128 r = _mm_rsqrt_ps(v);\n", "float32x4_t r = vrsqrteq_f32(v);\n",
                    "void f() { std::sample(a, b, o, 3, g); }\n", "std::random_device rd;\n", "double x = std::generate_canonical<double, 53>(g);\n", "__m128 r = _mm_rcp_ps(v);\n", "float32x4_t r = vrecpeq_f32(v);\n",
                    "__m128 r = __builtin_ia32_rsqrtps(v);\n", "void f() { vDSP_vadd(a, 1, b, 1, c, 1, n); }\n", "void f() { vvsinf(y, x, &n); }\n", "simd_float3 n = simd_fast_normalize(v);\n",
                    "float x = std::lerp(a, b, t);\n", "int r = rand();\n", "std::complex<double> z;\n", "double s = std::reduce(v.begin(), v.end());\n"):
            write("engine/core/src/a.cpp", bad)
            expect(f"an implementation-defined facility is flagged: {bad.strip()[:30]}", check_tree(root), True, "engine/core/src/a.cpp:1:")
        write("engine/core/src/a.cpp", "int a;\n")
        for rel in ("engine/core/tests", "cli", "tools/y", "templates/game"):
            (root / rel).mkdir(parents=True, exist_ok=True)
        random_found = "a standard-library random facility: use core::Rng"
        for rel, bad in (("engine/ui/src/u.cpp", "std::uniform_real_distribution<float> d(0.0f, 1.0f);\n"), ("engine/core/tests/t.cpp", "std::mt19937 g{42};\n"),
                         ("engine/ui/src/u.cpp", "#include <random>\n"), ("engine/ui/src/u.cpp", "std::mt19937_64 g;\n"), ("engine/ui/src/u.cpp", "std::minstd_rand0 g;\n"),
                         ("engine/ui/src/u.cpp", "std::ranlux48_base g;\n"), ("engine/ui/src/u.cpp", "std::knuth_b g;\n"), ("engine/ui/src/u.cpp", "std::default_random_engine g;\n"),
                         ("engine/ui/src/u.cpp", "std::linear_congruential_engine<std::uint32_t, 48271, 0, 2147483647> g;\n"), ("engine/ui/src/u.cpp", "std::seed_seq s{1, 2};\n"),
                         ("engine/ui/src/u.cpp", "mt19937 g;\n"), ("cli/main.cpp", "void f(G& g) { std::shuffle(v.begin(), v.end(), g); }\n"), ("tools/y/z.cpp", "int r = rand() % 6;\n"),
                         ("engine/core/tests/t.cpp", "std::random_device rd;\n"), ("tools/y/z.cpp", "int r = ::rand() % 6;\n"), ("tools/y/z.cpp", "void f() { ::srand(1); }\n"),
                         ("engine/ui/src/u.cpp", "void f(V& v, G& g) { std::ranges::shuffle(v, g); }\n"), ("engine/ui/src/u.cpp", "void f(V& v, O o, G& g) { std::ranges::sample(v, o, 3, g); }\n"),
                         ("tools/y/z.cpp", "int r = rand_r(&seed);\n"), ("tools/y/z.cpp", "double d = drand48();\n"), ("tools/y/z.cpp", "long x = random() % 6;\n"),
                         ("tools/y/z.cpp", "long x = ::random();\n"), ("engine/ui/src/u.cpp", "std::uint32_t r = arc4random_uniform(6);\n"),
                         ("engine/ui/src/u.cpp", "std :: uniform_int_distribution<int> d;\n"), ("engine/ui/src/u.cpp", "void f(V& v, G& g) { std::experimental::shuffle(v.begin(), v.end()); }\n"),
                         ("engine/ui/src/u.cpp", "int r = std::experimental::randint(1, 6);\n"), ("engine/core/src/table.inc", "X(std::mt19937)\n"),
                         ("engine/ui/src/u.cpp", "/* a note */ std::mt19937 g;\n")):
            write(rel, bad)
            expect(f"a random facility in any engine, cli or tools source is flagged: {rel} {bad.strip()[:30]}", check_tree(root), True, f"{rel}:1: {random_found}")
            write(rel, "int a;\n")
        write("engine/ui/src/u.cpp", 'core::Rng r = core::Rng::stream(1, "ui.test");\nconst float u = r.uniform_f32();\ncore::shuffle(std::span<int>(v), r);\n'
                                     'my_shuffle(v);\nconst int k = my_rand(3) + x.rand();\nconst char* s = "std::mt19937";  // std::random_device\n'
                                     'x.shuffle(); obj.sample(3); p->rand(); ns::rand(3);\nconst char* w = "sample";  // a sample\n'
                                     'static AssetId random() noexcept;\nconst AssetId id = AssetId::random();\nconst int r = x.random() + q->random();\n'
                                     '/* std::mt19937 */ int a;\n/*\n * uses std::shuffle\n */\n')
        write("templates/game/g.cpp", "std::mt19937 g;\n")
        expect("core::Rng, my_shuffle, members, strings, comments and a file outside engine, cli and tools pass", check_tree(root), False)
        write("engine/ui/src/u.cpp", "std::random_device rd;\n")
        write(ALLOW_FILE, "engine/ui/src/u.cpp std::random_device rd; -- a secret\n")
        expect("a random facility on an allow line with a reason passes", check_tree(root), False)
        write("engine/ui/src/u.cpp", "float f(float a) { return std::sin(a); }\n")
        expect("a random allow line that matches nothing is flagged", check_tree(root), True, f"{ALLOW_FILE}:1:")
        write(ALLOW_FILE, "")
        write("engine/core/src/a.cpp", "float f(float a) { return std::pow(10.0f, a); }\n")
        write(ALLOW_FILE, "engine/core/src/a.cpp std::pow(10.0f, a) -- per-frame image math\n")
        expect("an allow line with a reason passes", check_tree(root), False)
        write(ALLOW_FILE, "engine/core/src/a.cpp std::pow(10.0f, a)\n")
        expect("an allow line without a reason is flagged", check_tree(root), True, ALLOW_FILE)
        write(ALLOW_FILE, "engine/core/src/a.cpp std::pow(10.0f, a) -- reason\nengine/core/src/a.cpp std::exp(x) -- stale\n")
        expect("an allow line that matches nothing is flagged", check_tree(root), True, f"{ALLOW_FILE}:2:")
        write(ALLOW_FILE, "")
        write("engine/core/src/a.cpp", "float f(float a) { return std::pow(10.0f, a); }\n")
        write(SOURCES_FILE, "engine/core/\n!engine/core/src/a.cpp -- the implementation\n")
        expect("a file left out with a reason passes", check_tree(root), False)
        write(SOURCES_FILE, "engine/core/\n!engine/core/src/a.cpp\n")
        expect("a file left out without a reason is flagged", check_tree(root), True, SOURCES_FILE)
        write(SOURCES_FILE, "engine/core/\nengine/missing/\n")
        expect("a listed path that does not exist is flagged", check_tree(root), True, SOURCES_FILE)
        write("engine/core/src/a.cpp", "int a;\n")
        lib = "engine/shaders/library/renderer"
        write(f"{lib}/pyr.slang", "import helper;\nfloat m(float a, float b) { return min(a, b); }\n")
        write(f"{lib}/helper.slang", "float h(float a) { return a * 2.0; }\n")
        write(SOURCES_FILE, f"engine/core/\n{lib}/pyr.slang\n")
        expect("a listed shader without JAGE_PRECISE_FLOAT is flagged", check_tree(root), True, f"{lib}/pyr.slang:1:")
        write(f"{lib}/pyr.slang", f"{PRECISE_MARKER}\nimport helper;\nfloat m(float a, float b) {{ return min(a, b); }}\n")
        expect("a listed precise shader without open intrinsics passes", check_tree(root), False)
        write(f"{lib}/pyr.slang", f"{PRECISE_MARKER}\nimport helper;\nfloat m(float3 a) {{ return length(a); }}\n")
        expect("an open intrinsic in a precise shader is flagged with file and line", check_tree(root), True, f"{lib}/pyr.slang:3:")
        write(f"{lib}/pyr.slang", f"{PRECISE_MARKER}\nimport helper;\nfloat m(float a, float b) {{ return min(a, b); }}\n")
        write(f"{lib}/helper.slang", "float h(float a) { return rsqrt(a); }\n")
        expect("an open intrinsic in a module a precise shader imports is flagged", check_tree(root), True, f"{lib}/helper.slang:1:")
        write(SOURCES_FILE, "engine/core/\n")
        write(f"{lib}/cull.slang", f"{PRECISE_MARKER}\nfloat c(float a) {{ return sin(a) + x.sin(a); }}\n")
        expect("an unlisted shader that declares JAGE_PRECISE_FLOAT is checked too", check_tree(root), True, f"{lib}/cull.slang:2:")
        for name in ("cull", "pyr", "helper"):
            os.remove(root / f"{lib}/{name}.slang")
        write(SOURCES_FILE, "engine/core/\n")
        write(ALLOW_FILE, "")
        write("engine/core/src/a.cpp", "int a;\n")
        cc("-O2 -ffp-contract=off")
        expect("the classes' base tree and build pass", check_tree(root) + check_build(root, build), False)
        # item 1: the lists and their tables in manual 02
        write(MANUAL, table.replace("| `jage_csg_render` | CSG drawing |\n", ""))
        expect("a RELAXED target missing from the manual's table is flagged", check_tree(root), True, "jage_csg_render, which the table")
        write(MANUAL, table.replace("| `jage_ui` | UI layout |\n", "| `jage_ui` | UI layout |\n| `jage_editor` | tools |\n"))
        expect("a table row the list lacks is flagged", check_tree(root), True, "jage_editor is in the table but not in")
        write(MANUAL, table.replace("| `jage_ui` | UI layout |", "| `jage_ui` | |"))
        expect("a RELAXED row without a reason is flagged", check_tree(root), True, "jage_ui has no reason")
        write(MANUAL, table.replace("| `csg/render.hpp` | `jage_csg_render` |\n", ""))
        expect("a relaxed header missing from the manual's table is flagged", check_tree(root), True, "csg/render.hpp, which the table")
        write(MANUAL, table)
        write(POLICY_FILE, policy.replace("csg/render.hpp", "csg/render.hpp csg/gone.hpp"))
        write(MANUAL, table.replace("| `csg/render.hpp` | `jage_csg_render` |\n", "| `csg/render.hpp` | `jage_csg_render` |\n| `csg/gone.hpp` | none |\n"))
        expect("a listed relaxed header the tree lacks is flagged", check_tree(root), True, "csg/gone.hpp, which no include/jage/ folder below engine/ holds")
        write(POLICY_FILE, policy.replace("jage_ui jage_csg_render", "jage_ui jage_csg_render <layout>_exe"))
        write(MANUAL, table.replace("| `jage_ui` | UI layout |\n", "| `jage_ui` | UI layout |\n| `<layout>_exe` (`jage_player_layout`) | the shipped players |\n"))
        expect("<layout>_exe without the layout function's property is flagged", check_tree(root), True, "<layout>_exe, which no CMakeLists.txt defines")
        write("engine/ui/CMakeLists.txt", "add_library(jage_ui STATIC src/u.cpp)\ntarget_include_directories(jage_ui PUBLIC include)\n# JAGE_FP_PLAYER_LAYOUT\n")
        expect("<layout>_exe with the layout function's property passes", check_tree(root), False)
        write("engine/ui/CMakeLists.txt", "add_library(jage_ui STATIC src/u.cpp)\ntarget_include_directories(jage_ui PUBLIC include)\n")
        write(POLICY_FILE, policy)
        write(MANUAL, table)
        # item 2: each unit's flags match its target's class
        cc(relaxed_flags, "engine/ui/src/u.cpp")
        expect("a RELAXED unit with the RELAXED flags passes", check_build(root, build), False)
        cc(relaxed_flags.replace("-ffp-contract=on", "-ffp-contract=fast-honor-pragmas"), "engine/ui/src/u.cpp")
        expect("a RELAXED fast-honor-pragmas unit is flagged", check_build(root, build), True, "fast-math flag")
        cc(relaxed_flags + " -ffp-contract=fast", "engine/ui/src/u.cpp")
        expect("a RELAXED unit with -ffp-contract=fast is flagged", check_build(root, build), True, "fast-math flag")
        cc(relaxed_flags + " -ffp-contract=off", "engine/ui/src/u.cpp")
        expect("a RELAXED unit whose strict interface flag comes last is flagged", check_build(root, build), True, "last contraction flag")
        cc(relaxed_flags.replace("-fno-math-errno ", ""), "engine/ui/src/u.cpp")
        expect("a RELAXED unit without -fno-math-errno is flagged", check_build(root, build), True, "without -fno-math-errno")
        cc("-O2 -ffp-contract=on -fno-fast-math -fno-finite-math-only -fno-math-errno -DJAGE_FP_RELAXED=1", "engine/ui/src/u.cpp")
        expect("a RELAXED unit with -fno-fast-math after the contraction flag is flagged", check_build(root, build), True, "after -fno-fast-math")
        cc("-O2 -ffp-contract=off -fno-fast-math -ffp-contract=on")
        expect("a STRICT on unit is flagged", check_build(root, build), True, "RELAXED flag")
        cc("-O2 -ffp-contract=off -DJAGE_FP_RELAXED=1")
        expect("a STRICT unit with the RELAXED define is flagged", check_build(root, build), True, "RELAXED flag")
        cc("-O2 " + " ".join("/clang:" + f if f.startswith("-f") else "/D" + f[2:] for f in relaxed_flags.split()[1:]), "engine/ui/src/u.cpp", compiler="clang-cl.exe")
        expect("a clang-cl RELAXED unit through /clang: passes", check_build(root, build), False)
        cc("/O2 /fp:precise /DJAGE_FP_RELAXED=1", "engine/ui/src/u.cpp", compiler="cl.exe")
        expect("a cl.exe RELAXED unit passes", check_build(root, build), False)
        cc("/O2 /fp:precise /fp:contract /DJAGE_FP_RELAXED=1", "engine/ui/src/u.cpp", compiler="cl.exe")
        expect("a cl.exe RELAXED unit with /fp:contract is flagged", check_build(root, build), True, "/fp:contract")
        cc("/O2 /DJAGE_FP_RELAXED=1", "engine/ui/src/u.cpp", compiler="cl.exe")
        expect("a cl.exe RELAXED unit without /fp:precise is flagged", check_build(root, build), True, "/fp:precise")
        cc("/O2 /fp:precise /fp:contract", compiler="cl.exe")
        expect("a cl.exe STRICT unit with /fp:contract is flagged", check_build(root, build), True, "RELAXED flag")
        cc("-O2 -ffp-contract=off", target="jage_unknown")
        expect("a unit of a target without a class is flagged", check_build(root, build), True, "jage_unknown has no floating-point class")
        cc("-O2 -ffp-contract=off -fdenormal-fp-math=preserve-sign")
        expect("a denormal mode other than ieee is flagged", check_build(root, build), True, "fast-math flag")
        os.remove(build / CLASSES_FILE)
        expect("a build without fp_classes.tsv is flagged", check_build(root, build), True, CLASSES_FILE)
        (build / CLASSES_FILE).write_text("jage_core\tSTRICT\t1\njage_csg\tSTRICT\t1\njage_ui\tRELAXED\t0\njage_csg_render\tRELAXED\t0\n", encoding="utf-8")
        # item 3: flags and pragmas in the tree
        write("engine/core/CMakeLists.txt", core_cmake + "target_compile_options(jage_core PRIVATE -ffp-contract=fast-honor-pragmas)\n")
        expect("fast-honor-pragmas in a CMake file is flagged", check_tree(root), True, "engine/core/CMakeLists.txt:3:")
        write("engine/core/CMakeLists.txt", core_cmake + "target_compile_options(jage_core PRIVATE -ffp-contract=on)\n")
        expect("-ffp-contract=on outside the policy file is flagged", check_tree(root), True, "engine/core/CMakeLists.txt:3:")
        write("engine/core/CMakeLists.txt", core_cmake)
        fast_block = "float f(float a, float b) {\n#pragma clang fp contract(fast)\n    return a * b + 1.0f;\n}\n"
        write("engine/ui/src/u.cpp", fast_block)
        cc(relaxed_flags, "engine/ui/src/u.cpp")
        expect("a block-scoped contract(fast) in a RELAXED .cpp passes", check_tree(root) + check_build(root, build), False)
        write("engine/ui/src/u.cpp", "float f(float a, float b) {\n    #pragma clang fp reassociate(on)\n    return a + b;\n}\n")
        expect("a block-scoped reassociate(on) in a RELAXED .cpp passes", check_tree(root) + check_build(root, build), False)
        write("engine/core/src/a.cpp", fast_block)
        cc("-O2 -ffp-contract=off")
        expect("a block-scoped contract(fast) in a STRICT .cpp is flagged", check_tree(root) + check_build(root, build), True, "engine/core/src/a.cpp:2:")
        write("engine/core/src/a.cpp", "int a;\n")
        write("engine/ui/src/u.cpp", "namespace x {\n#pragma clang fp reassociate(on)\nfloat f(float a, float b) { return a + b; }\n}\n")
        expect("a file-scope reassociate(on) is flagged", check_tree(root), True, "engine/ui/src/u.cpp:2:")
        write("engine/ui/include/jage/ui/u.hpp", "#pragma once\ninline float u(float a, float b) {\n#pragma clang fp contract(fast)\n    return a * b + 1.0f;\n}\n")
        expect("a contract(fast) block in a header is flagged", check_tree(root), True, "engine/ui/include/jage/ui/u.hpp:3:")
        write("engine/ui/include/jage/ui/u.hpp", "#pragma once\ninline float u(float a) { return a * 2.0f; }\n")
        write("engine/ui/src/u.cpp", "int u;\n")
        write("engine/core/src/a.cpp", "#pragma STDC  FP_CONTRACT ON\nint a;\n")
        expect("#pragma STDC FP_CONTRACT ON outside a function is flagged", check_tree(root), True, "engine/core/src/a.cpp:1:")
        write("engine/core/src/a.cpp", "float f(float a, float b) {\n    _Pragma( \"STDC FP_CONTRACT ON\" )\n    return a * b + 1.0f;\n}\n")
        cc("-O2 -ffp-contract=off")
        expect("_Pragma(\"STDC FP_CONTRACT ON\") in a STRICT .cpp is flagged", check_tree(root) + check_build(root, build), True, "engine/core/src/a.cpp:2:")
        write("engine/core/src/a.cpp", "#pragma STDC FP_CONTRACT OFF\n_Pragma(\"STDC FP_CONTRACT DEFAULT\")\nint a;\n")
        expect("STDC FP_CONTRACT OFF and DEFAULT pass", check_tree(root), False)
        write("engine/core/src/a.cpp", "int a;\n")
        for bad in ("#pragma float_control(precise, off)\n", "float f(float a) {\n#pragma float_control(precise, off)\n    return a;\n}\n", "#pragma clang fp reciprocal(on)\n"):
            write("engine/ui/src/u.cpp", bad)
            expect(f"float_control(precise, off) and reciprocal(on) are flagged anywhere: {bad.strip()[:40]}", check_tree(root), True, "engine/ui/src/u.cpp:")
        write("engine/ui/src/u.cpp", "// #pragma clang fp contract(fast)\n/* #pragma float_control(precise, off) */\nfloat f(float a) { return std::sin(a); }\n")
        expect("pragmas in comments pass", check_tree(root), False)
        # item 4: strict headers
        write("engine/core/include/jage/core/w.hpp", "#pragma once\ninline double w(double a) { return a * a + 1.0; }\n")
        expect("an unwrapped strict header is flagged", check_tree(root), True, "engine/core/include/jage/core/w.hpp")
        write("engine/core/CMakeLists.txt", core_cmake + "target_include_directories(jage_core PUBLIC tools/include)\n")
        (root / "engine/core/tools/include/jage/core").mkdir(parents=True)
        write("engine/core/tools/include/jage/core/t.hpp", "#pragma once\ninline double t(double a) { return a * a + 1.0; }\n")
        expect("an unwrapped header in a STRICT target's second include folder is flagged", check_tree(root), True, "engine/core/tools/include/jage/core/t.hpp")
        os.remove(root / "engine/core/tools/include/jage/core/t.hpp")
        write("engine/core/CMakeLists.txt", core_cmake)
        write("engine/core/include/jage/core/w.hpp", "#pragma once\nJAGE_FP_STRICT_BEGIN\n#include <cmath>\ninline double w(double a) { return a * a; }\nJAGE_FP_STRICT_END\n")
        expect("a BEGIN before the last #include is flagged", check_tree(root), True, "after its last #include")
        write("engine/core/include/jage/core/w.hpp", "#pragma once\n#include <cmath>\nnamespace w {\nJAGE_FP_STRICT_BEGIN\ninline double w(double a) { return a * a; }\n}\nJAGE_FP_STRICT_END\n")
        expect("a BEGIN inside a namespace's block is accepted as file scope only outside functions", check_tree(root), False)
        write("engine/core/include/jage/core/w.hpp", "#pragma once\n#include <cmath>\nJAGE_FP_STRICT_BEGIN\ninline double w(double a) { return a * a; }\nJAGE_FP_STRICT_END\ninline int x() { return 1; }\n")
        expect("a header whose last line is not END is flagged", check_tree(root), True, "ends with JAGE_FP_STRICT_END")
        write("engine/core/include/jage/core/w.hpp", "#ifndef W_H\n#define W_H\n#include <math.h>\nJAGE_FP_STRICT_BEGIN\ndouble w(double a) { return a * a; }\nJAGE_FP_STRICT_END\n#endif\n")
        expect("END before an include guard's closing #endif passes", check_tree(root), False)
        write("engine/core/include/jage/core/w.hpp", "#pragma once\n#include <cmath>\nJAGE_FP_STRICT_BEGIN\ninline double w(double a) { return std::sin(a); }\nJAGE_FP_STRICT_END\n")
        expect("libm in a wrapped strict header is flagged as class A", check_tree(root), True, "engine/core/include/jage/core/w.hpp:4: a platform transcendental")
        write("engine/core/include/jage/core/w.hpp", '#pragma once\n#include "jage/csg/render.hpp"\nint w();\n')
        expect("a strict header including a listed relaxed header is flagged", check_tree(root), True, "w.hpp:2: a strict header includes the relaxed header")
        os.remove(root / "engine/core/include/jage/core/w.hpp")
        write("engine/core/include/jage/core/n.hpp", "#pragma once\n// float and double in a comment\nint n();\n")
        expect("a strict header without float code needs no pair", check_tree(root), False)
        write("engine/core/src/a.cpp", '#include "jage/csg/render.hpp"\nint a;\n')
        cc("-O2 -ffp-contract=off")
        expect("a strict source including a listed relaxed header is flagged", check_build(root, build), True, "engine/core/src/a.cpp:1: a source of a STRICT target")
        write("engine/core/src/bridge.hpp", '#pragma once\n#include "jage/csg/render.hpp"\n')
        write("engine/core/src/a.cpp", '#include "bridge.hpp"\nint a;\n')
        expect("a strict source reaching a listed relaxed header through a private header is flagged", check_build(root, build), True,
               "engine/core/src/a.cpp through the private header engine/core/src/bridge.hpp:2: a source of a STRICT target")
        os.remove(root / "engine/core/src/bridge.hpp")
        write("engine/core/src/a.cpp", "int a;\n")
        cc(relaxed_flags, "engine/csg/src/render.cpp")
        expect("a relaxed source including a listed relaxed header passes", check_build(root, build), False)
        detail = "#pragma once\n#include <cmath>\nnamespace c {\ninline double dot(double a, double b, double x, double y) { return a * x + b * y; }\n}\n"
        write("engine/csg/src/detail.hpp", detail)
        write("engine/csg/src/csg.cpp", '#include "detail.hpp"\nint c;\n')
        write("engine/csg/src/render.cpp", '#include "jage/csg/render.hpp"\n#include "detail.hpp"\n')
        both = (("engine/csg/src/csg.cpp", "-O2 -ffp-contract=off"), ("engine/csg/src/render.cpp", relaxed_flags))
        cc("-O2 -ffp-contract=off", more=both)
        expect("an unwrapped private header that STRICT and RELAXED sources include is flagged", check_build(root, build), True, "engine/csg/src/detail.hpp:2: a private header")
        write("engine/csg/src/detail.hpp", detail.replace("#include <cmath>\n", "#include <cmath>\nJAGE_FP_STRICT_BEGIN\n") + "JAGE_FP_STRICT_END\n")
        expect("a wrapped shared private header passes", check_build(root, build), False)
        write("engine/csg/src/detail.hpp", detail)
        write("engine/csg/src/render.cpp", '#include "jage/csg/render.hpp"\n')
        expect("a private header that only STRICT sources include needs no pair", check_build(root, build), False)
        write("engine/csg/src/csg.cpp", "int c;\n")
        os.remove(root / "engine/csg/src/detail.hpp")
        write(POLICY_FILE, policy.replace("jage_ui jage_csg_render", "jage_ui jage_csg_render jage_ui_unit_a"))
        write(MANUAL, table.replace("| `jage_ui` | UI layout |\n", "| `jage_ui` | UI layout |\n| `jage_ui_unit_a` | a unit of a loop |\n"))
        write("engine/ui/CMakeLists.txt", "add_library(jage_ui STATIC src/u.cpp)\ntarget_include_directories(jage_ui PUBLIC include)\nforeach(u IN ITEMS jage_ui_unit_a jage_ui_unit_b)\n    add_library(${u} OBJECT src/u.cpp)\nendforeach()\n")
        expect("a RELAXED target a foreach loop defines by name passes", check_tree(root), False)
        write("engine/ui/CMakeLists.txt", "add_library(jage_ui STATIC src/u.cpp)\ntarget_include_directories(jage_ui PUBLIC include)\n")
        write(POLICY_FILE, policy)
        write(MANUAL, table)
        # item 5: fp_sources.txt paths
        cc("-O2 -ffp-contract=off", more=(("engine/csg/src/csg.cpp", "-O2 -ffp-contract=off"), ("engine/csg/src/render.cpp", relaxed_flags), ("engine/ui/src/u.cpp", relaxed_flags)))
        write(SOURCES_FILE, "engine/core/\nengine/csg/\n")
        expect("a mixed fp_sources.txt directory is flagged", check_build(root, build), True, f"{SOURCES_FILE}:2: the directory engine/csg/ holds")
        write(SOURCES_FILE, "engine/core/\nengine/csg/src/\n")
        expect("a directory holding a RELAXED source is flagged", check_build(root, build), True, "engine/csg/src/render.cpp, which is not STRICT")
        write(SOURCES_FILE, "engine/core/\nengine/csg/include/\n")
        expect("a directory holding a listed relaxed header is flagged", check_build(root, build), True, "engine/csg/include/jage/csg/render.hpp")
        write(SOURCES_FILE, "engine/core/\nengine/ui/src/u.cpp\n")
        expect("a file of a RELAXED target is flagged", check_build(root, build), True, "engine/ui/src/u.cpp is compiled by a RELAXED target")
        write(SOURCES_FILE, "engine/core/\nengine/csg/include/jage/csg/render.hpp\n")
        expect("a listed relaxed header as a file entry is flagged", check_build(root, build), True, "is not a strict header")
        write(SOURCES_FILE, "engine/core/\nengine/csg/src/csg.cpp\nengine/core/include/jage/core/v.hpp\n")
        expect("the files of a STRICT target and a strict header pass", check_tree(root) + check_build(root, build), False)
        write(SOURCES_FILE, "engine/core/\n")
        # item 6: world writes inside a step in RELAXED sources
        u = "engine/ui/src/u.cpp"
        (root / "docs/api").mkdir(parents=True, exist_ok=True)
        write(COMPONENTS_DOC, "# Component reference\n\n## Spark\n\nVersion 1, 4 bytes.\n\n## Transform\n\nVersion 1, 40 bytes.\n")
        write("engine/core/src/c.cpp", "JAGE_SCHEMA_IMPL(Spark, 1, true) {\n    b.presentation();\n    JAGE_FIELD(t);\n}\nJAGE_SCHEMA_IMPL(Transform, 1, true) { JAGE_FIELD(p); }\n")
        system = 'JAGE_SYSTEM("spark", "ui") {\n    s.group(schema::SystemGroup::Presentation).reads<Transform>().writes<WRITTEN>();\n}\n'
        write(u, system.replace("WRITTEN", "Spark"))
        cc(relaxed_flags, u)
        expect("a RELAXED system writing a presentation component passes", check_build(root, build), False)
        write(u, system.replace("WRITTEN", "Spark, scene::Transform"))
        expect("a RELAXED system writing a hashed component is flagged", check_build(root, build), True, f"{u}:1: a system of a RELAXED source writes Transform")
        write("engine/core/src/a.cpp", system.replace("WRITTEN", "scene::Transform"))
        cc("-O2 -ffp-contract=off")
        expect("a STRICT system writing a hashed component passes", check_build(root, build), False)
        write("engine/core/src/a.cpp", "int a;\n")
        provider = ("namespace {\nbool touch(ecs::World& w) { return w.has<Spark>(ecs::Entity{}); }\nbool spark(void* h) {\n    ecs::World& w = *world_of(h);\n"
                    "    return touch(w);\n}\nvoid fill(JageApi& t) { t.spark = &spark; }\nconst schema::Registration g_abi{[] { scripting::provide(&fill); }};\n}  // namespace\n"
                    "void setup(ecs::World& w) { w.set<Transform>(ecs::Entity{}, Transform{}); }\n")
        write(u, provider)
        cc(relaxed_flags, u)
        expect("a RELAXED ABI provider without writes passes, a setup write outside the step included", check_build(root, build), False)
        write(u, provider.replace("return w.has<Spark>(ecs::Entity{});", "return g_on.load(std::memory_order_relaxed);") + "void load(ecs::World& w) { w.set<Transform>(ecs::Entity{}, Transform{}); }\n")
        expect("a RELAXED ABI provider that reads an atomic beside a function named load passes", check_build(root, build), False)
        write(u, provider.replace("w.has<Spark>(ecs::Entity{})", "w.get<Transform>(ecs::Entity{}) != nullptr"))
        expect("a RELAXED ABI provider that writes a component through a function it calls is flagged", check_build(root, build), True,
               f"{u}:2: the RELAXED ABI provider of line 8 takes write access to a component in touch")
        write(u, provider.replace("void fill(JageApi& t) { t.spark = &spark; }", "void fill(JageApi& t) { t.spark = &spark; commands().add(ecs::Entity{}, ecs::type_id<Transform>()); }"))
        expect("a RELAXED ABI registration whose fill function writes is flagged", check_build(root, build), True, f"{u}:7: the RELAXED ABI provider of line 8 takes write access to a component in fill")
        write(u, provider.replace("scripting::provide(&fill); }", "scripting::provide(&fill); world().set<Transform>(ecs::Entity{}, Transform{}); }"))
        expect("a RELAXED ABI registration that writes is flagged", check_build(root, build), True, f"{u}:8: the RELAXED ABI provider of line 8 takes write access to a component in g_abi")
        attached = ("namespace {\nvoid move(ecs::World& w) { w.get<WRITTEN>(ecs::Entity{})->t = 1.0f; }\n}  // namespace\n"
                    "void attach(sim::Simulation& sim) {\n    sim::System s = sim::declared(\"spark\");\n    s.main = [](ecs::World& w, const sim::Tick&, void*) {\n"
                    "        move(w);\n    };\n    sim.add(std::move(s));\n}\n")
        write(u, attached.replace("WRITTEN", "Spark"))
        expect("a system a RELAXED source attaches, writing a presentation component, passes", check_build(root, build), False)
        write(u, attached.replace("WRITTEN", "scene::Transform"))
        expect("a system a RELAXED source attaches, writing a hashed component in a function it calls, is flagged", check_build(root, build), True,
               f"{u}:2: the system a RELAXED source attaches at line 6 writes Transform, not a presentation component, in move")
        (root / "engine/ui/tests").mkdir(exist_ok=True)
        write("engine/ui/tests/test_u.cpp", attached.replace("WRITTEN", "scene::Transform"))
        cc(relaxed_flags, "engine/ui/tests/test_u.cpp", target="jage_ui")
        expect("a system a RELAXED test attaches to its own world is not read", check_build(root, build), False)
        os.remove(root / "engine/ui/tests/test_u.cpp")
        cc(relaxed_flags, u)
        # item 7: derivation keys in RELAXED sources
        key = ("bool load(assets::DerivationCache& cache, std::span<const std::uint8_t> src, std::vector<std::uint8_t>& out) {\n    core::Sha256Hasher h;\n"
               "    h.update(src);\n    const core::Sha256 key = cache.relaxed_key(h.finish());\n    return cache.read(key, out);\n}\n")
        write(u, key)
        expect("a RELAXED read of a salted key passes", check_build(root, build), False)
        write(u, key.replace("cache.relaxed_key(h.finish())", "h.finish()"))
        expect("a RELAXED read without relaxed_key is flagged", check_build(root, build), True, f"{u}:5: a key built in a RELAXED source reaches the derivation cache")
        store = "bool keep(assets::DerivationCache& cache, std::span<const std::uint8_t> bytes) {\n    return cache.write(core::sha256(bytes), bytes);\n}\n"
        write(u, store)
        expect("a RELAXED storing call without relaxed_key is flagged", check_build(root, build), True, f"{u}:2: a key built in a RELAXED source reaches the derivation cache")
        write(u, "core::Sha256 k(const Parts& p, const ImpostorSettings& s) {\n    core::Sha256Hasher h;\n    h.update(p.bytes);\n    return assets::impostor_derivation_key(h.finish(), s);\n}\n")
        expect("a RELAXED source hash for impostor_derivation_key without relaxed_key is flagged", check_build(root, build), True, f"{u}:4: a key built in a RELAXED source")
        write(u, "bool keep(assets::DerivationCache& cache, std::span<const std::uint8_t> b) {\n    return cache.write(digest_of(b), b);\n}\n")
        expect("a key a RELAXED source builds through a helper is flagged", check_build(root, build), True, f"{u}:2: a key built in a RELAXED source")
        write(u, "bool all(assets::DerivationCache& cache, std::span<const Unit> units, std::vector<core::Sha256>& keys) {\n"
                 "    for (std::size_t k = 0; k < units.size(); ++k) keys[k] = streaming::unit_package_key(units[k]);\n    return cache.has(keys[0]);\n}\n")
        expect("a key a RELAXED source builds through an indexed assignment is flagged", check_build(root, build), True, f"{u}:3: a key built in a RELAXED source")
        out_param = ("bool keep(assets::DerivationCache& cache, std::span<const std::uint8_t> b) {\n    core::Sha256 k;\n    make_digest(b, k);\n"
                     "    return cache.write(k, b);\n}\n")
        write(u, out_param)
        expect("a key a RELAXED source builds through an out-parameter is flagged", check_build(root, build), True, f"{u}:4: a key built in a RELAXED source")
        write(u, "void make_digest(std::span<const std::uint8_t> b, core::Sha256& k, assets::DerivationCache& c) { k = c.relaxed_key(core::sha256(b)); }\n" + out_param)
        expect("an out-parameter of a helper of the same source that calls relaxed_key passes", check_build(root, build), False)
        write(u, "bool any(assets::DerivationCache& cache, const Entry& entry) {\n    for (const core::Sha256& key : entry.keys)\n"
                 "        if (cache.has(key)) return true;\n    return false;\n}\n")
        expect("a received key of a range-for passes", check_build(root, build), False)
        write(u, "bool cached(assets::Database& db, const Plan& plan, std::vector<std::uint8_t>& out) {\n    return db.derivations().read(plan.key, out);\n}\n")
        expect("a RELAXED read of a received key passes", check_build(root, build), False)
        write("engine/core/src/a.cpp", store)
        cc("-O2 -ffp-contract=off")
        expect("a STRICT storing call without relaxed_key passes", check_build(root, build), False)
        write("engine/core/src/a.cpp", "int a;\n")
        cc(relaxed_flags, u)
        write(u, key + "float shade(float a) { return std::sin(a); }\n")
        expect("a RELAXED producer calling libm is flagged", check_build(root, build), True, f"{u}:7: a platform transcendental, use core::detmath in a RELAXED source that calls the derivation cache")
        write(u, key + "void sum(const float* a, float* o) { vDSP_sve(a, 1, o, 4); }\n")
        expect("vDSP in a RELAXED key source is flagged", check_build(root, build), True, f"{u}:7: an implementation-defined numeric facility")
        write(u, key + "float f(float a, float b) {\n#pragma clang fp reassociate(on)\n    return a + b;\n}\n")
        expect("a reassociate(on) block in a RELAXED key source is flagged", check_build(root, build), True, f"{u}:8: a contraction or reassociation block")
        write(u, "float shade(float a) { return std::sin(a); }\n")
        expect("libm in a RELAXED source without derivation cache calls passes", check_build(root, build), False)
        write(ALLOW_FILE, f"{u} return cache.write(core::sha256(bytes), bytes); -- the key of a strict producer\n")
        write(u, store)
        expect("an allowed key of a strict producer passes", check_tree(root) + check_build(root, build), False)
        write(u, store.replace("core::sha256(bytes)", "stored_key"))
        expect("an allow line of item 7 that matches nothing is flagged by the build check", check_tree(root) + check_build(root, build), True, f"{ALLOW_FILE}:1: matches no finding")
        write(ALLOW_FILE, "")
        write(u, "int u;\n")
    print("fp_policy self-test " + ("passed" if ok else "FAILED"))
    return ok


def main():
    if "--self-test" in sys.argv[1:]:
        return 0 if self_test() else 1
    root = pathlib.Path(__file__).resolve().parents[2]
    findings = check_tree(root)
    args = [a for a in sys.argv[1:] if not a.startswith("-")]
    if args:
        findings += check_build(root, pathlib.Path(args[0]).resolve())
    for f in findings:
        print(f"fp_policy: {f}")
    print(f"fp_policy: {WRAPPED[0]} strict headers with float code carry JAGE_FP_STRICT_BEGIN and JAGE_FP_STRICT_END")
    if args:
        print(f"fp_policy: RELAXED sources hold {INSPECTED['systems']} system descriptions, {INSPECTED['attached']} attached system bodies, "
              f"{INSPECTED['providers']} ABI providers and {INSPECTED['cache calls']} derivation cache calls")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
