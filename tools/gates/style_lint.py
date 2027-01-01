#!/usr/bin/env python3
"""Style gate for prose and code comments: no em or en dashes (U+2014, U+2013), no deferral
words that hide scope (a feature is complete or removed), no comment block of three or
more consecutive lines in engine C++ and Slang files (licence headers excepted), no Unity in the generated docs of the
engine's own surface (docs/api) beyond the shader graph import's descriptions, no file of a Unity project in the engine's tree (project
conversion has its own repository; another program's tree may hold them). Exit 1 on any finding.
Static registries use jage/core/registry.hpp and token pasting uses jage/core/concat.hpp (manual 02, "Static registries").
A timing bound goes through `jage::test::timing_bound`, `timing_holds` or `hang_guard` (manual 02, "Timing bounds"): in a test source or a probe
source a check call fails the gate when it sits in one statement with `timing_asserted()` (or a name that returns it), or when it holds a value
read from a clock on the small side of a comparison with a constant. A bound the helper judges holds no check call, so it is never found.
A call whose arguments draw from a random stream in two or more of them fails: argument order is unspecified, and clang-cl evaluates
right to left where Clang on macOS and Linux evaluates left to right (manual 02, "Floating point").
A range-for over a call made on the result of a free or static function call (`for (x : Type::make(a).items())`,
`for (x : get(a)->list())`) fails in engine, cli and tests/testgame: when the first call returns by value, the temporary dies before
the loop on Clang 18 (C++20) and the loop reads freed memory; name the object first, or end the line with `// lint: outlives-loop`
where the first call returns a reference or pointer to something that outlives the loop. A direct data member (`make().items`)
is lifetime-extended and not matched; a call on a named object's method result (`obj.make().items()`) is not seen.
Device-bound tests consult `jage::test::graphics_device_declared()` through the shared helpers in `jage/test/test.hpp` and
`jage/test/rhi.hpp` (`require_graphics_device`, `require_native_backend`, `create_native_device`, `try_create_native_device`):
no test file outside `engine/test` may define a private copy (`has_native_backend`, `native_device`, `native_backend`, `no_device`),
scan `available_backends()` for `Backend::Null`, read `JAGE_REQUIRE_VULKAN` directly, or print an unconditional `"no native backend"` /
`"no native device"` / `"no Metal device: skipped"` skip. C#-bound tests decide through `jage/test/csharp.hpp`: an `if` over
`clr_available()` or `find_toolchain()` and a printed `"no C# toolchain"` or `"no CoreCLR"` are findings (manual 01, "Test presets").
Direct writes or removals in `engine/editor/src` fail: project files go through `FileTransaction` (`jage/editor/session_files.hpp`,
`EditStep`, `Session::apply_files`), with non-project files (cache, recovery, user state, explicit export outputs) listed with their
reasons in `EDITOR_RAW_WRITE_ALLOW` and `EDITOR_ROOT_WRITE_ALLOW`.
Usage: style_lint.py [--root <tree>] [<file or folder> ...] (tools/gates/gate_args.py): the engine checkout by default, another program's
tree with --root, only the named files with paths. style_lint.py --self-test proves that a finding is found, also in the engine/build subsystem, and that a nested worktree, a build tree and the engine's checkout in a module's tree are left alone."""
import bisect, os, pathlib, re, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "ci"))
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402
import gate_args  # noqa: E402

ENGINE = pathlib.Path(__file__).resolve().parents[2]
root = ENGINE
ONLY = None  # the tree-relative files and folders the arguments name (gate_args), None for the whole tree
patterns = [(re.compile("[–—]"), "em or en dash"),
            (re.compile(r"\b(TODO|FIXME|MVP|nice[- ]to[- ]have|phase 2|v2 later|for now|later on)\b", re.I), "deferral word")]
exts = {".md", ".hpp", ".cpp", ".h", ".c", ".cmake", ".txt", ".json", ".yml", ".yaml", ".py"}

COMMENT_BLOCK_EXTS = {".cpp", ".hpp", ".h", ".mm", ".slang"}
COMMENT_BLOCK_MAX_LINES = 2
LICENCE_MARKERS = ("Copyright", "License", "Licence", "SPDX", "Permission is hereby granted")
# third-party files kept in the tree as their authors wrote them, changed only on lines marked `JAGE:` (manual 35)
COMMENT_BLOCK_KEPT = {"engine/physics/jolt/Jolt/AABBTree/NodeCodec/NodeCodecQuadTreeHalfFloat.h", "engine/physics/jolt/Jolt/Geometry/GJKClosestPoint.h",
                      "engine/physics/jolt/Jolt/Physics/Collision/CastSphereVsTriangles.cpp"}
RAW_STRING = re.compile(r'R"([^()\\ ]{0,16})\(')
# docs/api describes JAGE's surface in JAGE's terms; a line of a Unity import command (CLI, its Python twin, an editor command) may name Unity
UNITY_WORD = re.compile(r"(?<![A-Za-z])(?i:unity)|(?<=[a-z])Unity")
IMPORT_COMMAND = re.compile(r"--unity-[a-z]+|jage shadergraph\b|editor command (shadergraph\.convert|shadergraph\.nodes)"
                            r"|^\| `?shadergraph`? \|"
                            r"|`(shadergraph\.convert|shadergraph\.nodes)`|^def shadergraph\(")
UNITY_KINDS = {".meta", ".unity", ".prefab", ".mat", ".asset", ".terrainlayer", ".shadergraph", ".shadersubgraph", ".unitypackage"}
UNITY_YAML = b"%TAG !u! tag:unity3d.com"
UNITY_NOTE = "a file of a Unity project (project conversion and its fixtures live in the converter's repository)"


def comment_spans(src):
    """Character spans of the // and /* */ comments in C++ or Slang source; strings are skipped."""
    spans, i, n = [], 0, len(src)
    while i < n:
        if src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            while j < n and src[j - 1] == "\\":
                j = src.find("\n", j + 1)
                if j < 0:
                    j = n
            spans.append((i, j))
            i = j
        elif src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            spans.append((i, j))
            i = j
        elif src[i] == "R" and src.startswith('R"', i) and (i == 0 or not (src[i - 1].isalnum() or src[i - 1] == "_")) and RAW_STRING.match(src, i):
            m = RAW_STRING.match(src, i)
            j = src.find(")" + m.group(1) + '"', m.end())
            i = n if j < 0 else j + len(m.group(1)) + 2
        elif src[i] == '"' or (src[i] == "'" and not (i > 0 and src[i - 1].isalnum())):
            q, j = src[i], i + 1
            while j < n and src[j] != q and src[j] != "\n":
                j += 2 if src[j] == "\\" else 1
            i = j + 1
        else:
            i += 1
    return spans


def long_comment_blocks(src):
    """(first line, last line) of every run of more than COMMENT_BLOCK_MAX_LINES comment lines without a licence marker."""
    lines = src.split("\n")
    starts, off = [], 0
    for line in lines:
        starts.append(off)
        off += len(line) + 1
    covered = [0] * len(lines)
    for a, b in comment_spans(src):
        for k in range(bisect.bisect_right(starts, a) - 1, bisect.bisect_right(starts, max(b - 1, a))):
            covered[k] += max(0, min(b, starts[k] + len(lines[k])) - max(a, starts[k]))
    only = [bool(line.strip()) and covered[k] >= len(line.strip()) for k, line in enumerate(lines)]
    trailing = [covered[k] > 0 and not only[k] for k in range(len(lines))]
    found, k = [], 0
    while k < len(lines):
        if only[k] or (trailing[k] and k + 1 < len(lines) and only[k + 1]):
            j = k
            while j + 1 < len(lines) and only[j + 1]:
                j += 1
            text = "\n".join(lines[k:j + 1])
            if j - k + 1 > COMMENT_BLOCK_MAX_LINES and not any(m in text for m in LICENCE_MARKERS):
                found.append((k + 1, j + 1))
            k = j + 1
        else:
            k += 1
    return found


def nested(folder, tree):
    """Whether a code folder of the tree is a checkout of its own: a module's tree that holds its engine as engine/."""
    return folder != tree and (folder / ".git").exists()


def source_files(base, tree):
    """Files below base, without the skipped folders, a build tree and a git worktree or repository nested in the checkout (gate_args.walk_dirs; engine/build is source)."""
    if nested(base, tree): return
    for folder, dirs, names in os.walk(base):
        here = pathlib.Path(folder)
        dirs[:] = gate_args.walk_dirs(tree, here, dirs)
        for name in sorted(names):
            if ONLY is not None and not gate_args.kept((here / name).relative_to(root).as_posix(), ONLY):
                continue
            yield here / name


TIMING_EXTS = {".cpp", ".hpp", ".mm"}
CLOCK = re.compile(r"\b(monotonic_ns|thread_cpu_ns|steady_clock|high_resolution_clock|system_clock)\b")
CHECK_CALL = re.compile(r"\b(JAGE_CHECK|check|CHECK)\s*\(")
IDENT = re.compile(r"[A-Za-z_]\w*")
CONSTANT = re.compile(r"(?<![\w.])(?:[1-9][\d']*(?:\.\d+)?|0\.\d*[1-9]\d*|\d[\d']*[eE][+-]?\d+)[a-zA-Z]*|\bk[A-Z]\w*")


TIME_KEY = re.compile(r'"([A-Za-z_]\w*_(?:ns|us|ms|secs?|seconds|latency|elapsed)(?:_(?:max|min|mean|worst|p\d+))?)"')


def code_only(src, keep_time_keys=False):
    """The source without comments and without the text of string literals (preserving duration key names when requested)."""
    out = list(src)
    for a, b in comment_spans(src):
        for i in range(a, b):
            if out[i] != "\n": out[i] = " "
    text = "".join(out)
    text = re.sub(r'R"([^()\\ ]{0,16})\(.*?\)\1"', lambda m: '""' + "\n" * m.group(0).count("\n"), text, flags=re.S)
    if not keep_time_keys:
        return re.sub(r'"(?:\\.|[^"\\\n])*"', '""', text)
    return re.sub(r'"(?:\\.|[^"\\\n])*"', lambda m: m.group(1) if (m := TIME_KEY.fullmatch(m.group(0))) else '""', text)


def function_bodies(src):
    """(start, end) of every outermost function body: a brace block that follows a closing parenthesis and no namespace, struct, class or enum."""
    found, stack = [], []
    for i, c in enumerate(src):
        if c == "{":
            head = src[max(0, i - 200):i]
            fn = re.search(r"\)\s*(?:const|noexcept|override)?\s*$", head) and not re.search(r"\b(?:namespace|struct|class|enum|union)\b[^;{}]*$", head)
            stack.append(("fn" if fn else "blk", i))
        elif c == "}" and stack:
            kind, start = stack.pop()
            if kind == "fn" and not any(k == "fn" for k, _ in stack): found.append((start, i))
    return found


def matching_paren(src, i):
    depth = 0
    for j in range(i, len(src)):
        depth += (src[j] == "(") - (src[j] == ")")
        if depth == 0: return j
    return -1


NUMBER_TYPE = re.compile(r"\b(?:double|float|int|long|short|unsigned|auto|(?:std::)?u?int(?:8|16|32|64)_t|(?:std::)?size_t|std::chrono::[\w:<>]+)\s*$")
FAIL_WORDS = re.compile(r"\bfail\w*|\bok\s*(?:=|&=)|\breturn\s+false\b|\b(?:JAGE_CHECK|check|CHECK)\s*\(\s*false")
NOT_PREDICATES = {"static_cast", "duration_cast", "duration", "int64_t", "double", "float", "size_t", "min", "max", "abs", "fabs", "llabs", "sqrt", "JAGE_CHECK", "check", "CHECK"}


def clock_names(src, bodies):
    """Names that read a clock when called: a function of a number type or a lambda of this source whose body holds a clock token."""
    names = set()
    for a, b in bodies:
        head = src[max(0, a - 160):a]
        m = re.search(r"(\w+)\s*\([^()]*\)\s*(?:const|noexcept)?\s*$", head)
        if m and NUMBER_TYPE.search(head[:m.start()]) and CLOCK.search(src[a:b]): names.add(m.group(1))
    for m in re.finditer(r"(\w+)\s*=\s*\[[^\]]*\]\s*(?:\([^)]*\))?\s*(?:->\s*[\w:<>]+\s*)?\{", src):
        depth, j = 0, m.end() - 1
        while j < len(src):
            depth += (src[j] == "{") - (src[j] == "}")
            if depth == 0: break
            j += 1
        if CLOCK.search(src[m.end():j]): names.add(m.group(1))
    return names


TIME_NAME = re.compile(r"(?:ns|us|ms|secs?|seconds|elapsed\w*|took\w*|latency\w*|\w+_(?:ns|us|ms|secs?|seconds|latency|elapsed)(?:_(?:max|min|mean|worst|p\d+))?|\w*[a-z](?:Ns|Us|Ms|Seconds|Latency|Elapsed))")


def time_named(text):
    """True when the text names a duration: an identifier or member ending in a time unit, not a k-constant."""
    return any(not re.match(r"k[A-Z]", w) and TIME_NAME.fullmatch(w) for w in IDENT.findall(text))


def first_argument(text):
    depth = 0
    for i, c in enumerate(text):
        depth += (c in "([{") - (c in ")]}")
        if c == "," and depth == 0: return text[:i]
    return text


def timing_findings(raw, named=False):
    """Line numbers of the checks and failing branches of one source that judge a timing bound by hand; `named` adds a value named
    as a duration (`frame_max_ns`, `counters().leave_ms`, `seconds`, or a JSON/map key such as `"longest_frame_ms"`) wherever it comes from."""
    src = code_only(raw, keep_time_keys=named)
    gates = {"timing_asserted"}
    for m in re.finditer(r"\b(?:bool|auto)\s+(\w+)\s*=[^;]*\btiming_asserted\b|\b(\w+)\s*\(\s*\)\s*\{\s*return[^;]*\btiming_asserted\b", src):
        gates.add(m.group(1) or m.group(2))
    hits = set()
    for m in CHECK_CALL.finditer(src):
        start = max(src.rfind(";", 0, m.start()), src.rfind("{", 0, m.start()), src.rfind("}", 0, m.start())) + 1
        end = matching_paren(src, m.end() - 1)
        if end < 0: continue
        if any(re.search(r"\b" + g + r"\b", src[start:end + 1]) for g in gates): hits.add(src.count("\n", 0, m.start()) + 1)
    bodies = function_bodies(src)
    callees = clock_names(src, bodies)
    clocked = re.compile(CLOCK.pattern + (r"|\b(?:" + "|".join(sorted(callees)) + r")\s*\(" if callees else ""))
    for a, b in bodies:
        body = src[a:b]
        statements = re.split(r"[;{}]", body)
        tainted = set()
        for _ in range(3):
            for st in statements:
                if not (clocked.search(st) or tainted & set(IDENT.findall(st))): continue
                m = re.match(r"\s*(?:[\w:<>,]+[\s&*]+)*?(\w+)\s*(?:=|\+=|-=|\*=)(?!=)", st)
                if m: tainted.add(m.group(1))
                tainted.update(re.findall(r"(\w+)\.(?:push_back|emplace_back)\(", st))

        def hot(text):
            return bool(clocked.search(text) or tainted & set(IDENT.findall(text)))

        # a local that takes a duration's name keeps it (`const double cost = leave_ns_max / 1e6`), and a local set to a number is a bound
        timed_locals, bound_locals = set(), set()
        for st in statements:
            m = re.match(r"\s*(?:[\w:<>,]+[\s&*]+)*?(\w+)\s*=(?!=)\s*(.*)", st, re.S)
            if not m: continue
            if re.fullmatch(r"\s*-?(?:\d[\d']*(?:\.\d+)?(?:[eE][+-]?\d+)?)[a-zA-Z]*\s*", m.group(2)): bound_locals.add(m.group(1))
            elif named and re.fullmatch(r"\s*[\w.:\->()\[\]]+(?:\s*[*/]\s*[\d.eE']+)*\s*", re.sub(r"\bstatic_cast<[^<>]*>", "", m.group(2))) and (time_named(m.group(2)) or timed_locals & set(IDENT.findall(m.group(2)))): timed_locals.add(m.group(1))

        def is_named(text):
            return time_named(text) or bool(timed_locals & set(IDENT.findall(text)))

        def bound(text):
            return bool(CONSTANT.search(text) or bound_locals & set(IDENT.findall(text)))

        def judges_time(expr, failing):
            """True when the expression bounds a clock-derived value by a constant: held below it (a check), failing above it (an `if`), as a rate, or through a predicate."""
            expr = re.sub(r"\b\w+(?:\.\w+)*\.(?:size|empty)\(\)", "", expr)
            expr = re.sub(r"\b[\w:]+<[^<>()]*>(?=\()", "", expr)
            for atom in re.split(r"&&|\|\|", expr):
                cmp_ = re.search(r"(?<![<>\-=!])(<=|>=|<|>)(?![<>=])", atom)
                if cmp_:
                    left, right = atom[:cmp_.start()], atom[cmp_.end():]
                    small, big = (left, right) if cmp_.group(1).startswith("<") else (right, left)
                    side, other = (big, small) if failing else (small, big)
                    if hot(side) and bound(other): return True
                    if named and is_named(side) and bound(other) and not is_named(other) and not hot(other): return True
                    for divisor in re.findall(r"/\s*\(?\s*([\w:.]+(?:\([^()]*\))?)", atom):
                        if hot(divisor) and CONSTANT.search(atom): return True
                else:
                    for call in re.finditer(r"\b([A-Za-z_][\w:]*)\s*\(([^()]*)\)", atom):
                        if call.group(1).split("::")[-1] not in NOT_PREDICATES and hot(call.group(2)) and CONSTANT.search(call.group(2)): return True
            return False

        for m in CHECK_CALL.finditer(body):
            end = matching_paren(body, m.end() - 1)
            if end >= 0 and judges_time(first_argument(body[m.end():end]), False): hits.add(src.count("\n", 0, a + m.start()) + 1)
        for m in re.finditer(r"\bif\s*\(", body):
            end = matching_paren(body, m.end() - 1)
            if end < 0: continue
            rest = body[end + 1:].lstrip()
            if rest.startswith("{"):
                depth, j = 0, 0
                while j < len(rest):
                    depth += (rest[j] == "{") - (rest[j] == "}")
                    if depth == 0: break
                    j += 1
                controlled = rest[:j + 1]
            else:
                controlled = rest.split(";", 1)[0]
            if FAIL_WORDS.search(controlled) and judges_time(body[m.end():end], True): hits.add(src.count("\n", 0, a + m.start()) + 1)
    return sorted(hits)


SLEEP = re.compile(r"\b(?:sleep_ns|sleep_ms|sleep_us|sleep_for|sleep_until|usleep)\s*\(")
COUNTED = re.compile(r"\s*\w+\s*<=?\s*(?:[1-9][\d']*|k[A-Z]\w*)(?:\s*[*/+-]\s*[\w']+)*\s*")


def conjuncts(cond):
    """The top-level `&&` parts of a condition."""
    parts, depth, start = [], 0, 0
    for i, c in enumerate(cond):
        depth += (c in "([{") - (c in ")]}")
        if depth == 0 and cond.startswith("&&", i):
            parts.append(cond[start:i])
            start = i + 2
    return parts + [cond[start:]]


def block_end(src, i):
    """The index of the brace that closes the block opening at i."""
    depth = 0
    for j in range(i, len(src)):
        depth += (src[j] == "{") - (src[j] == "}")
        if depth == 0: return j
    return len(src) - 1


def loop_parts(src, m):
    """(condition, body, end) of the loop whose keyword match is m, or None: the body without its nested loops' bodies is the caller's."""
    close = matching_paren(src, m.end() - 1)
    if close < 0: return None
    head = src[m.end():close]
    parts = head.split(";")
    cond = (parts[1] if len(parts) == 3 else "") if m.group(1) == "for" else head
    j = close + 1
    while j < len(src) and src[j].isspace(): j += 1
    if src.startswith("{", j):
        k = block_end(src, j)
        return cond, src[j + 1:k], k
    k = src.find(";", j)
    return None if k < 0 else (cond, src[j:k + 1], k)


def own_text(body):
    """A loop body without the bodies of the loops nested in it."""
    own = body
    for inner in reversed(list(re.finditer(r"\b(?:for|while)\s*\(", body))):
        c = matching_paren(body, inner.end() - 1)
        if c < 0: continue
        e = c + 1
        while e < len(body) and body[e].isspace(): e += 1
        e = block_end(body, e) if body.startswith("{", e) else body.find(";", e)
        own = own[:inner.start()] + own[(e if e >= 0 else len(body)) + 1:]
    return own


def split_top(text, sep=","):
    """The parts of text split at sep outside parentheses, brackets and braces."""
    parts, depth, start = [], 0, 0
    for i, c in enumerate(text):
        depth += (c in "([{") - (c in ")]}")
        if depth == 0 and c == sep:
            parts.append(text[start:i])
            start = i + 1
    return parts + [text[start:]]


HELPER_NAME = re.compile(r"\bauto\s+(\w+)\s*=\s*\[[^\]]*\]\s*\(|(?<![\w.>:])(\w+)\s*\(")
HELPER_TAIL = re.compile(r"\s*(?:const\s*|noexcept\s*|mutable\s*|->\s*[\w:<>]+\s*)*\{")
NOT_HELPERS = {"if", "for", "while", "switch", "catch", "return", "JAGE_TEST"}


def sleeping_helpers(src):
    """{name: [(body start, counted parameter index or None)]} of the local functions and lambdas: the index names the parameter when the body
    loops that parameter's count of times around a sleep (or a call of such a helper) without a clock or a deadline in the loop's condition."""
    heads = []
    for m in HELPER_NAME.finditer(src):
        name = m.group(1) or m.group(2)
        if name in NOT_HELPERS: continue
        close = matching_paren(src, m.end() - 1)
        tail = HELPER_TAIL.match(src, close + 1) if close > 0 else None
        if tail is None: continue
        names = [re.findall(r"[A-Za-z_]\w*", p.split("=")[0])[-1:] for p in split_top(src[m.end():close])]
        names = [n[0] if n else "" for n in names]
        start = tail.end() - 1
        heads.append((name, start, names, src[start + 1:block_end(src, start)]))
    helpers = {}
    for name, start, _, _ in heads: helpers.setdefault(name, []).append((start, None))
    for _ in range(3):
        for name, start, names, body in heads:
            for m in re.finditer(r"\b(for|while)\s*\(", body):
                loop = loop_parts(body, m)
                if loop is None: continue
                cond, inner, _ = loop
                if CLOCK.search(cond) or re.search(r"\.open\s*\(|HangDeadline", cond): continue
                counted = [i for i, n in enumerate(names) if n and any(re.fullmatch(r"\s*\w+\s*<=?\s*" + n + r"\s*", x) for x in conjuncts(cond))]
                if counted and sleeps(own_text(inner), helpers, start + 1 + m.start()):
                    helpers[name] = [(s0, counted[0] if s0 == start else i0) for s0, i0 in helpers[name]]
                    break
    return helpers


def helper_at(helpers, name, at):
    """The counted parameter of a counted-sleep helper when the nearest definition of name before position at is one, else None."""
    best = None
    for start, index in helpers.get(name, []):
        if start < at and (best is None or start > best[0]): best = (start, index)
    return None if best is None else best[1]


def sleeps(own, helpers, at):
    """True when the text sleeps or calls a counted-sleep helper defined before position at."""
    return bool(SLEEP.search(own)) or any(helper_at(helpers, c.group(1), at) is not None for c in re.finditer(r"\b(\w+)\s*\(", own))


DECLARATION = re.compile(r"\s*(?:(?:const|constexpr|static)\s+)*(?!return\b)[A-Za-z_][\w:]*(?:<[^;{}]*?>)?[\s*&]+[A-Za-z_]\w*\s*(?:=|\{|\(|;|,)")


def statement_end(src, i):
    """The index of the semicolon that ends the statement starting at i, outside parentheses, brackets and braces."""
    depth = 0
    for j in range(i, len(src)):
        depth += (src[j] in "([{") - (src[j] in ")]}")
        if depth < 0: return -1
        if depth == 0 and src[j] == ";": return j
    return -1


def next_check(src, k):
    """True when the statements after the semicolon at k, past local declarations, begin with a check."""
    while True:
        rest = src[k + 1:k + 2001]
        if CHECK_CALL.match(rest.lstrip()): return True
        if not DECLARATION.match(rest): return False
        k = statement_end(src, k + 1)
        if k < 0: return False


def counted_sleep_waits(raw):
    """Line numbers of a wait for a state counted in sleeps before a check: a loop whose condition holds a counter under a number beside a
    state and whose own body sleeps or calls a counted-sleep helper, and a counted-sleep helper called with a literal count; `HangDeadline`
    is the deadline. The check is the first statement after the local declarations that follow the loop or the call."""
    src = code_only(raw)
    helpers = sleeping_helpers(src)
    hits = set()
    for m in re.finditer(r"\b(for|while)\s*\(", src):
        loop = loop_parts(src, m)
        if loop is None: continue
        cond, body, k = loop
        parts = conjuncts(cond)
        if CLOCK.search(cond) or len(parts) < 2 or not any(COUNTED.fullmatch(x) for x in parts): continue
        if sleeps(own_text(body), helpers, m.start()) and next_check(src, k): hits.add(src.count("\n", 0, m.start()) + 1)
    for m in re.finditer(r"(?<![\w.>:])(\w+)\s*\(", src):
        index = helper_at(helpers, m.group(1), m.start())
        before = m.start() - 1
        while before >= 0 and src[before].isspace(): before -= 1
        if index is None or (before >= 0 and src[before] not in ";{}"): continue
        close = matching_paren(src, m.end() - 1)
        args = split_top(src[m.end():close])
        if close < 0 or index >= len(args) or not re.fullmatch(r"\s*(?:[1-9][\d']*|k[A-Z]\w*)\s*", args[index]): continue
        end = close + 1
        while end < len(src) and src[end].isspace(): end += 1
        if src.startswith(";", end) and next_check(src, end): hits.add(src.count("\n", 0, m.start()) + 1)
    return sorted(hits)


DRAW_EXTS = {".cpp", ".hpp", ".h", ".mm"}
DRAW = re.compile(r"(?:\.|->)\s*(?:next_u64|next_u32|below|range|chance|uniform|uniform_f32|normal|exponential|open_closed)\s*\(")
LOCAL_FUNCTION = re.compile(r"(?:\bauto\s+(\w+)\s*=\s*\[[^\]]*&[^\]]*\]\s*(?:\([^()]*\))?\s*(?:->\s*[\w:]+\s*)?|\b(\w+)\s*\([^()]*&[^()]*\)\s*(?:noexcept\s*)?)\{([^{}]*)\}")
STEP = re.compile(r"\b(\w+)\s*(?:=\s*\1\s*\*[^;]*\+|\^=\s*\1\s*(?:>>|<<))")
NOT_CALLS = {"if", "while", "for", "switch", "return", "sizeof", "alignof", "decltype", "catch", "static_assert", "noexcept", "requires"}


PRIVATE_REGISTRATION = re.compile(r"\b(?:struct|class)\s+\w*Registration\s*(?=\{|:|final\b)")
PRIVATE_CONCAT = re.compile(r"^[ \t]*#[ \t]*define\s+\w*_CONCAT2?\(", re.M)
# Existing static registries that also define token-paste helpers.
REGISTRY_WITH_CONCAT = {
    "engine/renderer/include/jage/renderer/quality.hpp": "feature keys and quality scenes",
    "engine/renderer/include/jage/renderer/renderer_settings.hpp": "renderer feature factories",
    "engine/build/include/jage/build/exporter.hpp": "exporters",
    "engine/python/include/jage/python/generator.hpp": "generator extensions",
    "engine/python/module/include/jage/python/bindings.hpp": "module bindings",
}
REGISTRATION_FILES = {
    "engine/core/include/jage/core/registry.hpp": "the static registry template",
    "engine/core/include/jage/core/version.hpp": "module identities may reach the link twice",
    "engine/schema/include/jage/schema/schema.hpp": "module-aware type system",
    "engine/scripting/include/jage/scripting/gameplay.hpp": "module side of the ABI",
    "engine/test/include/jage/test/test.hpp": "tests run in source order",
    "engine/scripting/tests/test_code_build.cpp": "test jobs with source-ordered setup",
    "engine/tween/src/abi_tween.cpp": "ABI and entity lifetime callbacks",
    "engine/audio/src/device_coreaudio.cpp": "ordered device backends",
    "engine/audio/src/device_pulse.cpp": "ordered device backends",
    "engine/audio/src/device_wasapi.cpp": "ordered device backends",
    "engine/ar/src/arcore/arcore_backend.cpp": "platform backend hook",
    "engine/ar/src/arcore/imu_android.cpp": "IMU source hook",
    "engine/ar/src/arcore/thermal_android.cpp": "thermal source hook",
    "engine/ar/src/arkit/arkit_backend.mm": "platform backend hook",
    "engine/ar/src/arkit/imu_ios.mm": "IMU source hook",
    "engine/ar/src/arkit/thermal_ios.mm": "thermal source hook",
    "engine/ecs/include/jage/ecs/determinism.hpp": "ECS scenarios",
    "engine/sim/include/jage/sim/sim.hpp": "sim scenarios",
    "engine/sim/include/jage/sim/run.hpp": "run hosts",
    **REGISTRY_WITH_CONCAT,
}
CONCAT_FILES = {
    "engine/core/include/jage/core/concat.hpp": "the shared pair",
    "engine/schema/include/jage/schema/schema.hpp": "schema macros",
    "engine/scripting/include/jage/scripting/gameplay.hpp": "gameplay macros",
    **REGISTRY_WITH_CONCAT,
}


def registry_findings(path, text):
    if path not in REGISTRATION_FILES:
        for m in PRIVATE_REGISTRATION.finditer(text):
            yield text.count("\n", 0, m.start()) + 1, "a private registration class (jage/core/registry.hpp, JAGE_REGISTER)"
    if path not in CONCAT_FILES:
        for m in PRIVATE_CONCAT.finditer(text):
            yield text.count("\n", 0, m.start()) + 1, "a private token-paste pair (jage/core/concat.hpp)"


def local_generators(text):
    """Names of the file's own functions and lambdas whose body steps a generator: s = s * a + c, s ^= s >> n, or a draw from a stream."""
    names = set()
    for m in LOCAL_FUNCTION.finditer(text):
        body = m.group(3)
        if STEP.search(body) or DRAW.search(body): names.add(m.group(1) or m.group(2))
    return names - NOT_CALLS


def unsequenced_draws(text):
    """Line numbers of calls with a random draw in two or more of their arguments."""
    draws = {m.start() for m in DRAW.finditer(text)}
    names = local_generators(text)
    if names: draws |= {m.start() for m in re.finditer(r"(?<![\w.>:])(?:" + "|".join(sorted(names)) + r")\s*\(", text)}
    lines, stack = [], []
    for i, c in enumerate(text):
        if i in draws:
            for f in stack:
                if f[0]: f[3].add(f[2])
        if c == "(":
            m = re.search(r"([A-Za-z_]\w*|\)|\]|>)\s*$", text[max(0, i - 80):i])
            stack.append([bool(m) and m.group(1) not in NOT_CALLS, i, 0, set()])
        elif c in "{[":
            stack.append([False, i, 0, set()])
        elif c in ")}]" and stack:
            call, start, _, args = stack.pop()
            if call and len(args) >= 2: lines.append(text.count("\n", 0, start) + 1)
        elif c == "," and stack and stack[-1][0]:
            stack[-1][2] += 1
    return sorted(lines)


def code_files(folder, tree):
    """Files below a code folder of the tree, as source_files."""
    if nested(folder, tree): return
    for here, dirs, names in os.walk(folder):
        here = pathlib.Path(here)
        dirs[:] = gate_args.walk_dirs(tree, here, dirs)
        for name in sorted(names):
            if ONLY is not None and not gate_args.kept((here / name).relative_to(root).as_posix(), ONLY):
                continue
            yield here / name


def timing_sources(base):
    """(path, test source) of the C++ sources the timing rule reads: engine tests and probes, and every source of cli, tests and tools."""
    for p in code_files(base / "engine", base):
        if p.suffix not in TIMING_EXTS: continue
        rel = p.relative_to(base / "engine").parts
        if "tests" in rel[:-1]: yield p, True
        elif "JAGE_TEST_SCENE_PROBE" in p.read_text(encoding="utf-8", errors="replace"): yield p, False
    for folder in ("cli", "tests", "tools"):
        if not (base / folder).is_dir(): continue
        for p in code_files(base / folder, base):
            if p.suffix in TIMING_EXTS: yield p, True


CMAKE_TIME = r"\$?\{?(\w*(?:_ms|_ns|_us|_s|seconds|took|elapsed|longest\w*|pause\w*|hitch\w*))\}?"
CMAKE_BOUND = re.compile(r"(?<!NOT )\b" + CMAKE_TIME + r"\s+GREATER(?:_EQUAL)?\s+\d|\bNOT\s+" + CMAKE_TIME + r"\s+(?:LESS(?:_EQUAL)?\s+\d|EQUAL\s+0\b)", re.I)
PY_BOUND = re.compile(r"(?:time\.(?:monotonic|perf_counter|time)\(\)\s*-\s*\w+|\b\w*(?:_ms|_ns|_us|_s|seconds|elapsed|took)\b)\s*<=?\s*\d")


FAILS = r"FATAL_ERROR|SEND_ERROR|\b(?:jage_test_)?fail\(|_bad TRUE"
CMAKE_INVERTED = re.compile(r"(?<!NOT )\b" + CMAKE_TIME + r"\s+LESS(?:_EQUAL)?\s+\d|\bNOT\s+" + CMAKE_TIME + r"\s+GREATER(?:_EQUAL)?\s+\d", re.I)


def later_branches(lines, k):
    """The text of the elseif and else branches of the if whose condition ends on line k, up to its endif."""
    depth, out, inside = 0, [], False
    for line in lines[k + 1:]:
        if re.match(r"\s*(?:if|foreach|while|function|macro)\s*\(", line): depth += 1
        elif re.match(r"\s*(?:endif|endforeach|endwhile|endfunction|endmacro)\s*\(", line):
            if depth == 0: break
            depth -= 1
        elif depth == 0 and re.match(r"\s*(?:elseif|else)\s*\(", line): inside = True
        if inside: out.append(line)
    return "\n".join(out)


def script_time_findings(text, suffix):
    """Line numbers of a CMake or Python test script that fail on a duration over a constant: an `if` whose body fails, an assert."""
    lines = text.split("\n")
    hits = []
    if suffix == ".cmake":
        for n, line in enumerate(lines):
            m = re.match(r"\s*(?:else)?if\s*\(", line)
            if not m: continue
            cond, k = line, n
            while cond.count("(") > cond.count(")") and k + 1 < len(lines):
                k += 1
                cond += " " + lines[k]
            body = []
            for line_after in lines[k + 1:k + 8]:
                if re.match(r"\s*(?:endif|else|elseif)\s*\(", line_after): break
                body.append(line_after)
            body = "\n".join(body)
            code = cond.split("#")[0]
            numbers = {v for v, val in re.findall(r"\bset\s*\(\s*(\w+)\s+(-?\d+(?:\.\d+)?)\s*\)", text)}
            code = re.sub(r"\b(GREATER(?:_EQUAL)?|LESS(?:_EQUAL)?|EQUAL)\s+\$?\{?(" + "|".join(sorted(numbers)) + r")\}?(?=[\s)])", r"\1 1", code) if numbers else code
            if CMAKE_BOUND.search(code) and re.search(FAILS, body): hits.append(n + 1)
            # the inverted form: the branch that holds the time ends the loop, a later branch of the same if fails
            elif CMAKE_INVERTED.search(code) and re.search(FAILS, later_branches(lines, k)): hits.append(n + 1)
    else:
        for n, line in enumerate(lines):
            code = line.split("#")[0]
            if re.match(r"\s*assert\b", code) and PY_BOUND.search(code): hits.append(n + 1)
            elif re.match(r"\s*if\b", code) and PY_OVER.search(code) and re.search(r"\bfail\w*\(|\braise\b|sys\.exit\(", code + "\n" + (lines[n + 1] if n + 1 < len(lines) else "")): hits.append(n + 1)
    return hits


PY_OVER = re.compile(r"(?:time\.(?:monotonic|perf_counter|time)\(\)\s*-\s*\w+|\b\w*(?:_ms|_ns|_us|_s|seconds|elapsed|took)\b)\s*>=?\s*\d")


def script_time_sources(base):
    """CMake and Python scripts of tests: under a tests folder of engine, and in cli, tests and tools."""
    for folder in ("engine", "cli", "tests", "tools"):
        if not (base / folder).is_dir(): continue
        for p in code_files(base / folder, base):
            if p.suffix not in (".cmake", ".py"): continue
            rel = p.relative_to(base).parts
            if folder == "engine" and "tests" not in rel[:-1]: continue
            if rel[:2] == ("tools", "gates"): continue
            yield p


ALLOW_FILE = "tools/gates/time_bounds_allow.txt"


def read_allow(base):
    """{(path, statement): reason} of the deliberate bounds: one `path | statement | reason` line each, the statement as the line reads."""
    allow, bad = {}, []
    f = base / ALLOW_FILE
    if not f.is_file(): return allow, bad
    for n, line in enumerate(f.read_text(encoding="utf-8").split("\n"), 1):
        if not line.strip() or line.startswith("#"): continue
        parts = [x.strip() for x in line.split(" | ")]
        if len(parts) != 3 or not all(parts): bad.append(f"{ALLOW_FILE}:{n}: an entry is `path | statement | reason`"); continue
        allow[(parts[0], " ".join(parts[1].split()))] = parts[2]
    return allow, bad


def time_bound_findings(base):
    """The raw time bounds of the tree that the allow-list does not name, and the allow-list's entries that name nothing."""
    allow, out = read_allow(base)
    used = set()
    note = "a timing bound checked by hand (jage::test::timing_bound, timing_holds or hang_guard, or an entry with its reason in " + ALLOW_FILE + ")"
    waits = "a wait for a state counted in sleeps before a check (jage::test::HangDeadline, or an entry with its reason in " + ALLOW_FILE + ")"
    found = []
    for p, test in timing_sources(base):
        text = p.read_text(encoding="utf-8", errors="replace")
        found += [(p, text, n, note) for n in timing_findings(text, test)]
        if test: found += [(p, text, n, waits) for n in counted_sleep_waits(text)]
    for p in script_time_sources(base):
        text = p.read_text(encoding="utf-8", errors="replace")
        found += [(p, text, n, note) for n in script_time_findings(text, p.suffix)]
    for p, text, n, why in found:
        rel = p.relative_to(base).as_posix()
        key = (rel, " ".join(text.split("\n")[n - 1].split()))
        if key in allow: used.add(key)
        else: out.append(f"{rel}:{n}: {why}")
    out += [f"{ALLOW_FILE}: `{path} | {st}` names no bound of the tree" for path, st in allow if (path, st) not in used and gate_args.kept(path, ONLY)]
    return out


RANGE_FOR_EXTS = {".cpp", ".hpp", ".h", ".mm"}
RANGE_ALLOW = "// lint: outlives-loop"
FREE_CALL = re.compile(r"(?<![\w.>:])((?:[A-Za-z_]\w*::)*[A-Za-z_]\w*)\s*\(")
CALL_ON_RESULT = re.compile(r"\s*(?:(?:\.|->)\s*[A-Za-z_]\w*\s*)+\(")
NOT_FUNCTIONS = {"if", "for", "while", "switch", "return", "sizeof", "alignof", "decltype", "static_cast", "const_cast", "reinterpret_cast", "noexcept"}


def range_for_on_temporaries(src):
    """Line numbers of range-fors whose range expression calls a member on the result of a free or static function call."""
    text = code_only(src)
    lines = src.split("\n")
    found = []
    for m in re.finditer(r"\bfor\s*\(", text):
        close = matching_paren(text, m.end() - 1)
        if close < 0: continue
        head = text[m.end():close]
        depth, colon = 0, -1
        for i, c in enumerate(head):
            if c in "([{<": depth += 1
            elif c in ")]}>": depth -= 1
            elif c == ";" and depth == 0: break
            elif c == ":" and depth == 0 and head[i - 1:i] != ":" and head[i + 1:i + 2] != ":": colon = i; break
        if colon < 0: continue
        rng = head[colon + 1:]
        hit = False
        for call in FREE_CALL.finditer(rng):
            if call.group(1).split("::")[-1] in NOT_FUNCTIONS: continue
            # a call inside another call's arguments ends with that call's full expression, before any loop
            if rng.count("(", 0, call.start()) != rng.count(")", 0, call.start()): continue
            end = matching_paren(rng, call.end() - 1)
            if end >= 0 and CALL_ON_RESULT.match(rng, end + 1): hit = True
        if not hit: continue
        line = text.count("\n", 0, m.start()) + 1
        last = text.count("\n", 0, close) + 1
        if not any(RANGE_ALLOW in lines[k - 1] for k in range(line, last + 1)): found.append(line)
    return found


TLS_NOTE = "namespace-scope thread_local without constinit (a thread's start runs a dynamic initializer, which under the static Windows runtime may run during exit: manual 28, \"Windows: what a build ships\")"
NAMESPACE_THREAD_LOCAL = re.compile(r"^(?:(?:static|inline|extern|constinit)\s+)*thread_local\b[^\n]*", re.M)


def thread_locals_without_constinit(src):
    """Line numbers of namespace-scope thread_locals (unindented) declared without constinit."""
    text = code_only(src)
    return [text.count("\n", 0, m.start()) + 1 for m in NAMESPACE_THREAD_LOCAL.finditer(text) if not re.match(r"(?:\w+\s+)*constinit\b", m.group(0))]


TLS_STRING_NOTE = "namespace-scope thread_local std::string (libstdc++'s string points into itself, so Clang with libstdc++ finds no constant initializer: a std::optional constructed on first use, manual 28, \"Windows: what a build ships\")"
THREAD_LOCAL_STRING = re.compile(r"\bthread_local\s+(?:const\s+)?std::(?:w|u8|u16|u32)?string\b(?!_view|\s*[*&])")


def thread_local_strings(src):
    """Line numbers of namespace-scope thread_locals whose type is a std::string itself."""
    text = code_only(src)
    return [text.count("\n", 0, m.start()) + 1 for m in NAMESPACE_THREAD_LOCAL.finditer(text) if THREAD_LOCAL_STRING.search(m.group(0))]


DEVICE_TEST_EXTS = {".cpp", ".hpp", ".h", ".mm"}
PRIVATE_DEVICE_HELPER = re.compile(
    r"\b(?:bool|auto|void|(?:std::)?unique_ptr<[^<>]*Device>)\s+"
    r"(?:has_native_backend|native_backend|native_device|no_device|storage_device|metal_device|ao_device|exposure_device|grading_device|clipmap_device)\s*\("
)
AVAILABLE_NULL_SCAN = re.compile(r"\bavailable_backends\s*\(\s*\)[^{;\n]{0,160}Backend::Null\b")
UNCONDITIONAL_DEVICE_SKIP = re.compile(r'"[^"\n]*(?:no native(?: GPU)? backend|no native device|no (?:Metal|D3D12) device: skipped)[^"\n]*"')
DIRECT_VULKAN_ENV = re.compile(r'"JAGE_REQUIRE_VULKAN"')
PRIVATE_CSHARP_LOOK = re.compile(r"\bif\s*\([^;{}]*\b(?:clr_available|find_toolchain)\s*\(")
PRIVATE_CSHARP_LINE = re.compile(r'"[^"\n]*(?:no C# toolchain|no CoreCLR|no \w+\.dll or runtime)[^"\n]*"')
CSHARP_NOTE = "a C# skip of its own (use jage::test::require_csharp or require_csharp_file of jage/test/csharp.hpp: it counts as skipped, and fails where C# is declared)"


def strip_comments(src):
    out = list(src)
    for a, b in comment_spans(src):
        for i in range(a, b):
            if out[i] != "\n": out[i] = " "
    return "".join(out)


def device_test_findings(raw):
    """(line, reason) of private graphics-device helpers, unconditional device skips and private C# skips in a test source."""
    no_comments = strip_comments(raw)
    code = code_only(raw)
    hits = []
    for m in PRIVATE_DEVICE_HELPER.finditer(code):
        hits.append((code.count("\n", 0, m.start()) + 1,
                     "private graphics-device test helper (use jage::test::require_graphics_device, require_native_backend or create_native_device)"))
    for m in AVAILABLE_NULL_SCAN.finditer(code):
        if "native_backend" in m.group(0): continue
        hits.append((code.count("\n", 0, m.start()) + 1,
                     "private available_backends() null scan (use jage::test::has_native_backend, require_native_backend or create_native_device)"))
    for m in DIRECT_VULKAN_ENV.finditer(no_comments):
        hits.append((no_comments.count("\n", 0, m.start()) + 1,
                     "private JAGE_REQUIRE_VULKAN check (use jage::test::graphics_device_declared or jage::test::vulkan_required)"))
    for m in UNCONDITIONAL_DEVICE_SKIP.finditer(no_comments):
        hits.append((no_comments.count("\n", 0, m.start()) + 1,
                     "unconditional graphics-device skip (use jage::test::require_graphics_device or jage::test::create_native_device)"))
    for text, rule in ((code, PRIVATE_CSHARP_LOOK), (no_comments, PRIVATE_CSHARP_LINE)):
        hits += [(text.count("\n", 0, m.start()) + 1, CSHARP_NOTE) for m in rule.finditer(text)]
    return sorted(set(hits))


def device_test_sources(base):
    for folder in ("engine", "tests"):
        root_dir = base / folder
        if not root_dir.is_dir(): continue
        for p in source_files(root_dir, base):
            if p.suffix not in DEVICE_TEST_EXTS: continue
            rel = p.relative_to(base).parts
            if rel[:2] == ("engine", "test"): continue
            if folder == "engine" and "tests" not in rel[:-1]: continue
            yield p


STAND_IN_EXTS = {".cpp", ".hpp", ".h", ".mm", ".py", ".cmake"}
STAND_IN_ALLOW = "lint: script-bytes"
SHELL_SHEBANG = re.compile(r"#!(?:/usr/bin/env[ \t]+|/usr/bin/|/bin/)(?:sh|bash|dash|zsh)(?![\w.-])")
SET_EU = re.compile(r"(?:\\n|\n)set -eu(?:\\n|\n|;| )")
FILE_COMMAND = re.compile(r"(?:(?<=\\n)|(?<![\w$./-]))(?:cp|mv|rm)[ \t]+")
COMMAND_END = re.compile(r"\\n|\n|;|&&|\|\|?")
EXPANSION = re.compile(r"\$(\{[^}]*\}|[A-Za-z_]\w*|[0-9@*#?!$]|\()")
GUARDED = re.compile(r"\{(?:[A-Za-z_]\w*|[0-9]+):\?[^}]*\}")


def stand_in_sources(base):
    """The test and tool sources that may write a shell stand-in: engine/**/tests, cli/**/tests, tests and tools."""
    for folder in ("engine", "cli", "tests", "tools"):
        if not (base / folder).is_dir(): continue
        for p in source_files(base / folder, base):
            if p.suffix not in STAND_IN_EXTS or p.resolve() == pathlib.Path(__file__).resolve(): continue
            if folder in ("engine", "cli") and "tests" not in p.relative_to(base / folder).parts[:-1]: continue
            yield p


def stand_in_findings(raw):
    """(line, reason) of a shell script a test writes: it starts with `set -eu`, and each cp, rm or mv operand it expands is `${name:?}`."""
    if not SHELL_SHEBANG.search(raw): return []
    lines = raw.split("\n")
    hits = []
    for m in SHELL_SHEBANG.finditer(raw):
        n = raw.count("\n", 0, m.start()) + 1
        if STAND_IN_ALLOW in lines[n - 1] or SET_EU.match(raw, m.end()): continue
        hits.append((n, "shell stand-in without `set -eu` right after its first line (manual 01, \"Stand-in scripts\")"))
    for n, line in enumerate(lines, 1):
        if STAND_IN_ALLOW in line: continue
        for m in FILE_COMMAND.finditer(line):
            command = COMMAND_END.split(line[m.end():], 1)[0]
            for e in EXPANSION.finditer(command):
                if e.group(1) == "0" or GUARDED.fullmatch(e.group(1)): continue
                hits.append((n, f"a cp, rm or mv of a stand-in expands ${e.group(1)} unguarded: write ${{name:?}} so an empty or missing value stops it"))
                break
    return sorted(set(hits))


GIT_LAUNCH = re.compile(r"""["']git["']|\bGIT_EXECUTABLE\b""")
GIT_MAKES = re.compile(r"""["']init["']|(?:\$\{\w+\}"?|GIT_EXECUTABLE\}"?)\s+(?:init|clone)\b""")
GIT_HELPERS = ("test_git", "isolated_git", "GitIsolation", "jage_test_isolate_git")
GIT_NOTE = ("a test makes a git repository without the helper that keeps the caller's GIT_ variables and configuration out "
            "(test_git.isolated_git, jage::test::GitIsolation or jage_test_isolate_git; manual 01, \"Git in tests\")")


def scratch_repository_lines(raw):
    """Lines of a test or tool source that make a git repository (init or clone) when the file names none of the git helpers."""
    if not GIT_LAUNCH.search(raw) or any(h in raw for h in GIT_HELPERS): return []
    return [n for n, line in enumerate(raw.split("\n"), 1) if GIT_MAKES.search(line)]


COUNTER = "csharp/Jage.Runtime/ThreadAllocations.cs"
COUNTER_NOTE = "a thread's managed bytes read directly, which a background collection can raise by a buffer's rest (ThreadAllocations, manual 22, \"Allocation analyser\")"


def direct_byte_counts(base):
    """C# files of the engine's tree that read the thread's byte count past the shared helper; another program's tree cannot reach it."""
    if not (base / COUNTER).is_file():
        return []
    return [f"{path}:{n}: {COUNTER_NOTE}" for folder in ("csharp", "engine", "templates", "tests") if (base / folder).is_dir()
            for p in source_files(base / folder, base) if p.suffix == ".cs" and (path := p.relative_to(base).as_posix()) != COUNTER
            for n, line in enumerate(p.read_text(encoding="utf-8", errors="replace").splitlines(), 1) if "GetAllocatedBytesForCurrentThread" in line]


EDITOR_WRITE_EXTS = {".cpp", ".hpp", ".h", ".mm"}
EDITOR_WRITE_NOTE = (
    "direct write or removal in engine/editor/src "
    "(project files go through FileTransaction via jage/editor/session_files.hpp, EditStep or Session::apply_files; manual 14, \"File transactions\")"
)
EDITOR_NEVER_DIRECT = re.compile(
    r"\bassets::write_project_file\s*\("
    r"|(?:->|\.)\s*save_document\s*\("
    r"|\bstd::ofstream\b"
    r"|\bstd::filesystem::remove(?:_all)?\s*\("
)
EDITOR_ROOT_WRITE = re.compile(
    r"\bwrite_project_(?:path|text)\s*\("
    r"|(?:->|\.)\s*write_file\s*\("
)
EDITOR_ROOT_WRITE_ALLOW = {
    "engine/editor/src/blender_commands.cpp": "writes ephemeral .jage/blender exchange files",
    "engine/editor/src/commands.cpp": "implements write_project_output for explicit export paths",
    "engine/editor/src/world_commands.cpp": "writes explicit play-mode ecs::Snapshot file",
}
EDITOR_RAW_WRITE = re.compile(
    r"\bplatform::(?:write_text|write_file|write_file_below|remove_file|remove_directory|replace_file)\s*\("
)
EDITOR_RAW_WRITE_ALLOW = {
    "engine/editor/src/asset_file_commands.cpp": "removes failed partial copy outside FileTransaction during asset.export",
    "engine/editor/src/asset_thumbs.cpp": "writes thumbnail PNGs under cache/",
    "engine/editor/src/commands.cpp": "writes explicit external output paths in write_project_output",
    "engine/editor/src/editor_cli.cpp": "removes restart marker and writes CLI --screenshot output",
    "engine/editor/src/editor_commands.cpp": "removes cache/ scratch report files",
    "engine/editor/src/impostor_commands.cpp": "writes and removes the impostor preview's tree, picture and report under cache/",
    "engine/editor/src/key_presets.cpp": "writes personal presets under user EditorState",
    "engine/editor/src/layout_commands.cpp": "writes user layouts.json under user EditorState",
    "engine/editor/src/manual_site.cpp": "writes static docs site in manual-html --out",
    "engine/editor/src/mcp_text.cpp": "prunes oversized MCP text spill files under cache/",
    "engine/editor/src/new_project.cpp": "stages and cleans up brand-new project creation",
    "engine/editor/src/own_editor.cpp": "writes and removes a terminal's start script under user EditorState",
    "engine/editor/src/preferences.cpp": "writes user preferences under user EditorState",
    "engine/editor/src/project_migrations.cpp": "writes temp staging files for project_update",
    "engine/editor/src/project_update.cpp": "commits and rolls back locked engine-version migrations under ProjectLock",
    "engine/editor/src/restart.cpp": "writes and clears editor restart state under user EditorState",
    "engine/editor/src/session.cpp": "writes cache/project-id, cache markers, user preferences and removes legacy save.journal",
    "engine/editor/src/session_files.cpp": "removes CacheStageFolder temporary directories under cache/",
    "engine/editor/src/session_save.cpp": "invalidates derived world index cache files after save",
    "engine/editor/src/start_view.cpp": "writes and removes writability probe in chosen new-project folder",
    "engine/editor/src/streamed_world.cpp": "spills streamed client packages under cache/",
    "engine/editor/src/terrain_unsaved.cpp": "writes and cleans cache/recovery/terrain records, copies and crashed-cut rollback",
    "engine/editor/src/thumb_render.cpp": "writes thumbnail PNGs under cache/",
    "engine/editor/src/tour.cpp": "writes user tour progress under user EditorState",
    "engine/editor/src/unsaved_work.cpp": "writes and cleans cache/recovery/documents and cache/recovery/kept copies",
}


def editor_direct_write_findings(base):
    """Findings for direct file writes or removals in engine/editor/src outside FileTransaction."""
    src_dir = base / "engine" / "editor" / "src"
    if not src_dir.is_dir():
        return []
    out = []
    for p in source_files(src_dir, base):
        if p.suffix not in EDITOR_WRITE_EXTS:
            continue
        path = p.relative_to(base).as_posix()
        code = code_only(p.read_text(encoding="utf-8", errors="replace"))
        lines = set()
        for m in EDITOR_NEVER_DIRECT.finditer(code):
            lines.add(code.count("\n", 0, m.start()) + 1)
        if path not in EDITOR_ROOT_WRITE_ALLOW:
            for m in EDITOR_ROOT_WRITE.finditer(code):
                lines.add(code.count("\n", 0, m.start()) + 1)
        if path not in EDITOR_RAW_WRITE_ALLOW:
            for m in EDITOR_RAW_WRITE.finditer(code):
                lines.add(code.count("\n", 0, m.start()) + 1)
        for line in sorted(lines):
            out.append(f"{path}:{line}: {EDITOR_WRITE_NOTE}")
    return out


def unity_file(path):
    if path.suffix.lower() in UNITY_KINDS:
        return True
    with open(path, "rb") as f:
        return UNITY_YAML in f.read(64)


# Camera hardware depth, distinct from distances in metres and the lights' depth maps.
CAMERA_Z = r"\b(?:raw_?depth|device_?depth|camera_?depth|(?:clip|ndc|position)\.z|zmin|zmax)\b"
CAMERA_TEST = re.compile(rf"{CAMERA_Z}\s*(?:[<>]|[!=]=)|(?:[<>]=?|[!=]=)\s*{CAMERA_Z}|\b(?:min|max)\(\s*{CAMERA_Z}", re.I)
LIGHT_NDC = {"lighting.slang", "skin.slang", "fog_lights.slang", "light_shafts.slang", "mist.slang"}


def raw_camera_test(name, line):
    if name == "camera_depth.slang":
        return False
    if name in LIGHT_NDC:
        line = line.replace("ndc.z > 1.0", "").replace("ndc.z <= stored", "")
    if name == "occlusion_receivers.slang":
        line = line.replace("clip.z >= 0.0", "").replace("max(clip.z, 0.0)", "")
    if name == "impostor.slang":
        line = line.replace("max(clip.z / clip.w, i.position.z)", "")
    return CAMERA_TEST.search(line) is not None


def scan(base, engine):
    out = direct_byte_counts(base)
    if engine:
        out += [f"{p.relative_to(base).as_posix()}:1: {UNITY_NOTE}" for p in source_files(base, base) if p.is_file() and unity_file(p)]
    for p in source_files(base, base):
        if p.suffix not in exts or p.resolve() == pathlib.Path(__file__).resolve(): continue  # the pattern list names the words
        for n, line in enumerate(p.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            for rx, what in patterns:
                if rx.search(line):
                    out.append(f"{p.relative_to(base).as_posix()}:{n}: {what}")
    api = base / "docs" / "api"
    if api.is_dir():
        for p in sorted(api.iterdir()):
            if not p.is_file(): continue
            for n, line in enumerate(p.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
                if UNITY_WORD.search(line) and not IMPORT_COMMAND.search(line.strip()):
                    out.append(f"{p.relative_to(base).as_posix()}:{n}: Unity in the engine's surface docs")
    # the engine's rule covers engine/; another program's tree (--root) has its sources wherever it keeps them
    for p in source_files(base / "engine" if (base / "engine").is_dir() and not nested(base / "engine", base) else base, base):
        if p.suffix not in COMMENT_BLOCK_EXTS or p.relative_to(base).as_posix() in COMMENT_BLOCK_KEPT: continue
        if p.suffix == ".slang" and "tests" not in p.relative_to(base).parts:
            for n, line in enumerate(code_only(p.read_text(encoding="utf-8", errors="replace")).splitlines(), 1):
                if raw_camera_test(p.name, line):
                    out.append(f"{p.relative_to(base).as_posix()}:{n}: compare camera depth through camera_depth.slang")
        for first, last in long_comment_blocks(p.read_text(encoding="utf-8", errors="replace")):
            out.append(f"{p.relative_to(base).as_posix()}:{first}-{last}: comment block of {last - first + 1} lines (limit {COMMENT_BLOCK_MAX_LINES})")
    out += time_bound_findings(base)
    for folder in ("engine", "cli", "tests", "tools"):
        if not (base / folder).is_dir(): continue
        for p in source_files(base / folder, base):
            if p.suffix not in DRAW_EXTS: continue
            text = code_only(p.read_text(encoding="utf-8", errors="replace"))
            path = p.relative_to(base).as_posix()
            for line, reason in registry_findings(path, text):
                out.append(f"{path}:{line}: {reason}")
            for line in unsequenced_draws(text):
                out.append(f"{p.relative_to(base).as_posix()}:{line}: random draws in two arguments of one call (unspecified order: name each draw first)")
    for folder in ("engine", "cli", "tests/testgame"):
        if not (base / folder).is_dir(): continue
        for p in source_files(base / folder, base):
            if p.suffix not in RANGE_FOR_EXTS: continue
            for line in range_for_on_temporaries(p.read_text(encoding="utf-8", errors="replace")):
                out.append(f"{p.relative_to(base).as_posix()}:{line}: range-for over a call on a function's result (a temporary dies before the loop: name it first)")
            for line in thread_locals_without_constinit(p.read_text(encoding="utf-8", errors="replace")):
                out.append(f"{p.relative_to(base).as_posix()}:{line}: {TLS_NOTE}")
            for line in thread_local_strings(p.read_text(encoding="utf-8", errors="replace")):
                out.append(f"{p.relative_to(base).as_posix()}:{line}: {TLS_STRING_NOTE}")
    for p in device_test_sources(base):
        for line, reason in device_test_findings(p.read_text(encoding="utf-8", errors="replace")):
            out.append(f"{p.relative_to(base).as_posix()}:{line}: {reason}")
    for p in stand_in_sources(base):
        raw = p.read_text(encoding="utf-8", errors="replace")
        for line, reason in stand_in_findings(raw):
            out.append(f"{p.relative_to(base).as_posix()}:{line}: {reason}")
        for line in scratch_repository_lines(raw):
            out.append(f"{p.relative_to(base).as_posix()}:{line}: {GIT_NOTE}")
    out += editor_direct_write_findings(base)
    return out


TIMING_BAD = """JAGE_TEST(a, clock) {
    const auto t0 = platform::monotonic_ns();
    work();
    const auto took = platform::monotonic_ns() - t0;
    JAGE_CHECK(took < 5'000'000);  // FLAG
    check(platform::monotonic_ns() - t0 <= kBudgetNs, "inside the budget");  // FLAG
}
JAGE_TEST(a, gate) {
    if (jage::test::timing_asserted()) JAGE_CHECK(rate > 20);  // FLAG
    const bool timed = kBuild && jage::test::timing_asserted();
    if (timed) check(ratio <= 0.75, "ratio");  // FLAG
}
double stamp() { return platform::monotonic_ns() / 1e9; }
JAGE_TEST(a, forms) {
    const auto t0 = platform::monotonic_ns();
    const double seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
    JAGE_CHECK(bytes / seconds > 20);  // FLAG
    JAGE_CHECK(fast_enough(seconds, 5));  // FLAG
    if (seconds > 5) fail("slow");  // FLAG
    if (seconds > 5) { return false; }  // FLAG
    const auto elapsed = [&] { return platform::monotonic_ns() - t0; };
    JAGE_CHECK(elapsed() < kBudgetNs);  // FLAG
    JAGE_CHECK(stamp() - 1 < 5);  // FLAG
}
"""
TIMING_GOOD = """JAGE_TEST(a, helper) {
    jage::test::timing_bound("x", Bound::Below, 5, "ms", [&] {
        const auto t0 = platform::monotonic_ns();
        work();
        return static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    });
    jage::test::hang_guard("y", seconds, 600, "s");
    const auto t0 = platform::monotonic_ns();
    JAGE_CHECK(platform::monotonic_ns() - t0 >= 2'000'000);
    JAGE_CHECK(rtts.size() > 5 && count < 10);
    while (platform::monotonic_ns() - t0 < 10'000'000'000) {}
    const bool timed = jage::test::timing_asserted();
    for (int i = 0; i < (timed ? 15 : 1); ++i) {}
    if (seconds > 5) { ++slow; }
    JAGE_CHECK(fast_enough(count, 5) && bytes / count > 20);
    // JAGE_CHECK(took < 5) in a comment and "JAGE_CHECK(took < 5)" in a string are no check
}
"""

NAMED_BAD = """JAGE_TEST(a, named) {
    check(z.counters().leave_ns_max / 1e6 <= 6.44, "the leave is quick");  // FLAG
    check(jage::test::sanitized() || ms <= 6.44, "at most 6.44 ms: " + std::to_string(ms));  // FLAG
    JAGE_CHECK(a.frame_max_ns < 16'700'000);  // FLAG
    JAGE_CHECK(first->info.seconds() < 0.6);
    JAGE_CHECK(r.rtt_ms > 300 && kLimitMs < 5 && frame_ms <= budget_ms && count < 4);
    JAGE_CHECK(at_ns > 0 && bytes < 64);
    const double cost = static_cast<double>(z.counters().leave_ns_max) / 1e6;
    JAGE_CHECK(cost <= 6.44);  // FLAG
    const double limit = 6.44;
    JAGE_CHECK(took_ms <= limit);  // FLAG
    JAGE_CHECK(number(s, "fade", "longest_frame_ms") <= kFluidFrameMs);  // FLAG
    JAGE_CHECK(number(s, "shaders", "shader_ms") >= 0);
    const double worst = std::max(a_ms, b) * 2;
    JAGE_CHECK(worst < 1.0);
}
"""
SLEEPS_BAD = """JAGE_TEST(a, waits) {
    for (int i = 0; i < 40 && (i < 2 || r.pending() != 0); ++i) {  // FLAG
        d.step();
        p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(r.pending() == 0);
    for (int i = 0; i < kSteps / 5 && !done; ++i) p::sleep_ns(5'000'000);  // FLAG
    check(done, "done");
    const jage::test::HangDeadline wait;
    for (int i = 0; (i < 2 || r.pending() != 0) && wait.open(); ++i) { d.step(); p::sleep_ns(1'000'000); }
    JAGE_CHECK(r.pending() == 0);
    for (int i = 0; i < 30; ++i) { server.update(); p::sleep_ns(2'000'000); }
    JAGE_CHECK(quiet);
    for (int i = 0; i < 20 && go; ++i) {
        while (frames < i) p::sleep_ns(100'000);
        lose();
    }
    JAGE_CHECK(lost);
    for (int i = 0; i < 40 && busy(); ++i) p::sleep_ns(1'000'000);
    report();
    for (int i = 0; i < 60 * 30 && e.active(v); ++i) { e.frame(1.0 / 60); p::sleep_ns(16'666'667); }  // FLAG
    const std::uint64_t underruns = e.stats().stream_underruns;
    JAGE_CHECK(!e.active(v));
}
JAGE_TEST(a, helpers) {
    auto run = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            server.update();
            for (Peer* p : peers) p->update();
            platform::sleep_ns(2'000'000);
        }
    };
    run(150);  // FLAG
    const ecs::Entity ship = harbour_ship(client);
    check(client.world().alive(ship), "the ship arrived");
    run(30);  // FLAG
    check(crane_y(client.world()) == 25.0f, "the crane moved on the client");
    for (int i = 0; i < 2000 && crane_y(client.world()) != 31.0f; ++i) run(1);  // FLAG
    JAGE_CHECK(crane_y(client.world()) == 31.0f);
    run(frames_wanted);
    check(moved, "a count the test computes");
    run(20);
    send(gm, edit);
    for (int i = 0; i < 10; ++i) run(1);
    check(quiet, "a fixed run with no state in its condition");
    auto session = [&](const std::function<void(Session&, int)>& each, int frames) {
        for (int i = 0; i < frames; ++i) { client.update(); each(client, i); platform::sleep_ns(5'000'000); }
    };
    session([&](Session& c, int i) {  // FLAG
        seen = c.world().alive(harbour_ship(c));
    }, 200);
    check(seen, "the ship is back");
    auto steady = [&](int frames) { for (int i = 0; i < frames && wait.open(); ++i) p::sleep_ns(1'000'000); };
    steady(5);
    check(done, "a deadline in the loop's condition");
}
static void pump(Session& s, int n) {
    for (int k = 0; k < n; ++k) { s.update(); std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
}
JAGE_TEST(a, nearest) {
    pump(session, kPumpFrames);  // FLAG
    JAGE_CHECK(done);
    auto run = [&](int frames) {
        for (int i = 0; i < frames; ++i) { now += kFrame; local.update(now); }
    };
    run(120);
    check(steps == 60, "the nearest run steps a clock the test moves and sleeps not");
}
"""
SCRIPT_BAD = """if(_longest GREATER_EQUAL 100)
    message(FATAL_ERROR "a frame of play over 100 ms")
endif()
if(NOT _resume_ns LESS 1000000000 OR _x)
    fail("slow")
endif()
if(_longest GREATER_EQUAL 100)
    message(STATUS "reported only")
endif()
if(NOT gc_max_pause_ns LESS_EQUAL 1000000)
    set(_alpha_bad TRUE)
endif()
foreach(attempt 1 2)
    if(pause_ns LESS_EQUAL 1000000)
        break()
    elseif(attempt EQUAL 2)
        message(FATAL_ERROR "paused twice")
    endif()
endforeach()
set(_limit 100)
if(_longest GREATER_EQUAL _limit)
    fail("long")
endif()
if(_switch_longest GREATER_EQUAL 100)
    jage_test_fail("a frame of play over 100 ms")
endif()
"""
PY_BAD = """start = time.monotonic()
assert time.monotonic() - start < 10, "killed"
assert took_ms <= 5
assert len(rows) < 10
if time.monotonic() - start > 5:
    fail("slow")
if count > 5:
    fail("many")
"""
ALLOW = """# path | statement | reason
engine/x/tests/named.cpp | JAGE_CHECK(first->info.seconds() < 0.6); | a clip's length, not a time
engine/x/tests/named.cpp | JAGE_CHECK(gone_ms < 1); | stale
"""


DRAWS_BAD = """void f(Rng& rng, Rng* r) {
    place(rng.uniform() - 0.5, rng.uniform());  // FLAG
    const Ship s = make(w,
                        r->normal(0, 1), r->below(4));  // FLAG
    push(std::max(rng.uniform(), 0.5), helper(rng.normal()));  // FLAG
    pick(rng.uniform_f32(), r->uniform_f32());  // FLAG
}
void g(std::uint32_t seed) {
    const auto next = [&seed] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    auto roll = [&](int n) { return static_cast<int>(dice.next_u64() % n); };
    place(next() % 3, next() % 5);  // FLAG
    place(roll(3),
          roll(5));  // FLAG
}
float step(std::uint64_t& s) { s ^= s >> 12; return float(s); }
void h(std::uint64_t s) { place(step(s), step(s)); }  // FLAG
"""
DRAWS_GOOD = """void f(Rng& rng) {
    const double a = rng.uniform(), b = rng.uniform();
    place(a, b, rng.exponential(1.0));
    const Vec v{rng.normal(), rng.normal()};
    const double s = rng.exponential(1.0) + rng.exponential(1.0);
    if (rng.chance(0.5) && rng.chance(0.5)) {}
    const auto t = rng.next_u64() >> rng.below(64);
    log("place(rng.uniform(), rng.uniform())");  // place(rng.uniform(), rng.uniform())
    const auto next = [&](std::string& out) { out = lines[at++]; return true; };
    place(next(a), next(b));
    place(it.next(), it.next());
}
"""


RANGE_BAD = """void f(const State& state) {
    for (const Mode& m : Sampler::full_band(state).modes()) use(m);  // FLAG
    for (const Mode& m : sampler_for(state)->modes()) use(m);  // FLAG
    for (auto& z : core::capture().list().items()) use(z);  // FLAG
}
"""
TLS_BAD = """thread_local std::vector<int> t_a(3);  // FLAG
static thread_local int t_b = 0;  // FLAG
extern thread_local bool t_c;  // FLAG
"""
TLS_STRING_BAD = """constinit thread_local std::string t_a;  // FLAG
constinit thread_local std::u16string t_b;  // FLAG
"""
TLS_GOOD = """constinit thread_local std::vector<int> t_a;
constinit thread_local std::optional<std::string> t_d;
constinit thread_local std::string_view t_e;
constinit thread_local const std::string* t_f = nullptr;
inline constinit thread_local bool t_b = false;
extern constinit thread_local bool t_c;
void f() {
    thread_local std::vector<int> local(3);
    // thread_local in a comment
}
"""
RANGE_GOOD = """void f(const State& state, Graph& graph) {
    const Sampler band = Sampler::full_band(state);
    for (const Mode& m : band.modes()) use(m);
    for (const Zone& z : core::capture().zones) use(z);
    for (const auto& p : graph.frame_data().passes) use(p);
    for (const auto& e : doc.find("x")->as_array()) use(e);
    for (const auto& q : engine().parameters()) use(q);  // lint: outlives-loop
    for (int i = 0; i < n(a).size(); ++i) use(i);
    for (const auto& v : make_list(state)) use(v);
    for (const Ref c : std::vector<Ref>(children_of(w, e).begin(), children_of(w, e).end())) use(c);
    // for (auto& x : make().items()) in a comment is no loop
}
"""

DEVICE_BAD = """namespace {
bool has_native_backend() {  // FLAG_HELPER
    for (const auto b : rhi::available_backends()) if (b != rhi::Backend::Null) return true;  // FLAG_SCAN
    return false;
}
std::unique_ptr<rhi::Device> native_device() { return nullptr; }  // FLAG_HELPER
}
JAGE_TEST(x, bad) {
    std::string v;
    JAGE_CHECK(!platform::get_env("JAGE_REQUIRE_VULKAN", v));  // FLAG_ENV
    if (!has_native_backend()) { std::printf("    no native backend: skipped\\n"); return; }  // FLAG_SKIP
}
"""

DEVICE_GOOD = """JAGE_TEST(x, good) {
    if (!jage::test::require_native_backend("rendering")) return;
    auto dev = jage::test::create_native_device("good-test", true, "rendering");
    if (!dev) return;
    // "no native backend" and has_native_backend() in comments are not flagged
}
"""

CSHARP_BAD = """JAGE_TEST(x, bad) {
    if (!jage::scripting::clr_available()) return;  // FLAG
    jage::scripting::Toolchain tc;
    std::string error;
    if (dll.empty() ||
        !sc::find_toolchain(tc, error)) return;
    if (!project(root)) { std::printf("    no C# toolchain: %s\\n", error.c_str()); return; }  // FLAG
    if (r.empty()) { std::printf("    no CoreCLR in this build: skipped\\n"); return; }  // FLAG
}
"""

CSHARP_GOOD = """JAGE_TEST(x, good) {
    jage::scripting::Toolchain tc;
    if (!jage::test::require_csharp(tc)) return;
    JAGE_CHECK(sc::find_toolchain(tc, error));
    // if (!clr_available()) and "no C# toolchain" in comments are not flagged
}
"""

STAND_IN_BAD = """JAGE_TEST(x, stand_in) {
    script(p::join(tools, "aapt2"), "#!/bin/sh\\nif [ \\"$1\\" = compile ]; then d=$2; fi\\n");  // FLAG
    script(p::join(tools, "zipalign"), "#!/bin/sh\\nset -eu\\ncp -R \\"$d/.\\" \\"${o:?}.d/\\"\\n");  // FLAG
    script(p::join(tools, "java"), "#!/bin/sh\\nset -eu\\nk=1; mv \\"${k:?}\\" \\"$(dirname x)\\"\\n");  // FLAG
    archive("#!/bin/sh\\necho run\\n");  // lint: script-bytes
    script(p::join(tools, "javac"), "#!/bin/sh\\nset -eu\\ncp \\"${5:?}\\" \\"${6:?}\\"; rm -f \\"$0.lock\\"\\n");
    JAGE_CHECK(run("cp", {"a", "b"}));
}
"""
STAND_IN_PY = '''STUB = r"""#!/usr/bin/env bash
set -eu
cp "${SRC:?}" "${DST:?}/x"
"""
LOOSE = "#!/bin/bash\\nrm -rf \\"$work\\"\\n"
'''


GIT_BAD_PY = 'subprocess.run(["git", "init", "-q"], cwd=repo)\n'
GIT_GOOD_PY = 'with isolated_git():\n    subprocess.run(["git", "init", "-q"], cwd=repo)\n'
GIT_BAD_CMAKE = 'set(G "${GIT_EXECUTABLE}" -C "${repo}")\nrun(${G} init -q)\nrun("${GIT_EXECUTABLE}" clone -q a b)\n'
GIT_GOOD_CPP = 'const jage::test::GitIsolation isolated;\nJAGE_CHECK(git(repo, {"init", "-q"}));\nbool git() { return run_process("git", a, r); }\n'
GIT_SRC_CPP = 'bool git() { return run_process("git", {"init", "-q"}, r); }\n'


REGISTRY_BAD = """struct PrivateRegistration {};
#define JAGE_X_CONCAT2(a, b) a##b
"""
REGISTRY_GOOD = """class PrivateRegistration;
// struct LocalRegistration final {};
const char* description = "struct WordRegistration {";
"""

EDITOR_WRITE_BAD = """void bad(Session& s, Project* project, Root* root) {
    platform::write_text("a.json", "{}");  // FLAG
    platform::remove_file("a.json");  // FLAG
    assets::write_project_file("a.json", "{}");  // FLAG
    project->save_document(doc, err);  // FLAG
    write_project_text(s, "path", "a.json", "{}", full, err);  // FLAG
    root->write_file("a.json", bytes, full, err);  // FLAG
    std::ofstream out("a.json");  // FLAG
}
"""
EDITOR_WRITE_GOOD = """void good(Session& s) {
    write_guarded_file(s, "a.json", "{}", opt, err);
    // platform::write_text("a.json", "{}");
    const char* msg = "project->save_document(doc, err)";
}
"""
EDITOR_WRITE_ALLOWED_RAW = """void ok_and_bad(Project* project) {
    platform::write_text("cache/project-id", "1");
    project->save_document(doc, err);  // FLAG
}
"""


def self_test():
    assert raw_camera_test("pass.slang", "if (deviceDepth < limit) discard;")
    assert raw_camera_test("pass.slang", "return min(clip.z, z);")
    assert not raw_camera_test("pass.slang", "return camera_nearer(clip.z, z, rev);")
    assert not raw_camera_test("pass.slang", "if (eye_depth > 40.0) discard;")
    dash = chr(0x2013)
    with temp_dir("style-lint") as tmp:
        base = pathlib.Path(tmp)
        count = "long before = GC.GetAllocatedBytesForCurrentThread();\n"
        for rel, text in ((COUNTER, count), ("tests/x/Calls.cs", "int a;\n" + count), ("a.md", f"one {dash} two\n"), (".claude/worktrees/x/b.md", f"one {dash} two\n"), ("nested/c.md", f"one {dash} two\n"),
                          ("nested/.git", "gitdir: elsewhere\n"), ("build/d.md", f"one {dash} two\n"),
                          ("tools/y/build/CMakeCache.txt", "CMAKE_BUILD_TYPE:STRING=Release\n"), ("tools/y/build/gen.md", f"one {dash} two\n"),
                          ("engine/build/src/x.cpp", f"int a;  // one {dash} two\nint b;\n// TODO later\nint c;\n// one\n// two\n// three\nint d;\n"),
                          ("engine/e.cpp", "// one\n// two\n// three\nint e;\n"), ("engine/x/tests/fixtures/crate.mat", "Material:\n"),
                          ("tools/y/seeds/scene.txt", "%YAML 1.1\n%TAG !u! tag:unity3d.com,2011:\n"), (".claude/worktrees/x/crate.mat", "Material:\n"), (".claude/worktrees/x/engine/f.cpp", "// one\n// two\n// three\nint f;\n"),
                          ("engine/x/src/registry_bad.hpp", REGISTRY_BAD), ("cli/registry_good.cpp", REGISTRY_GOOD),
                          ("engine/core/include/jage/core/registry.hpp", "struct Registration {};\n"),
                          ("engine/core/include/jage/core/concat.hpp", "#define JAGE_CONCAT(a, b) JAGE_CONCAT2(a, b)\n"),
                          ("engine/schema/include/jage/schema/schema.hpp", REGISTRY_BAD),
                          ("engine/x/tests/bad.cpp", TIMING_BAD), ("engine/x/tests/good.cpp", TIMING_GOOD), ("engine/x/src/probe.cpp", "JAGE_TEST_SCENE_PROBE(\"p\", \"x\", run);\n" + TIMING_BAD),
                          ("engine/x/src/plain.cpp", TIMING_BAD), ("engine/x/tests/named.cpp", NAMED_BAD), ("engine/x/tests/sleeps.cpp", SLEEPS_BAD), ("engine/x/tests/run.cmake", SCRIPT_BAD), ("engine/x/src/run.cmake", SCRIPT_BAD),
                          ("tools/y/check.py", PY_BAD), ("engine/build/tests/named.cpp", NAMED_BAD), ("tools/y/bound.cpp", NAMED_BAD), ("engine/x/src/named.cpp", NAMED_BAD), ("tools/gates/time_bounds_allow.txt", ALLOW), ("engine/x/src/draws.cpp", DRAWS_BAD), ("tools/y/draws_good.cpp", DRAWS_GOOD), ("engine/x/src/range_bad.cpp", RANGE_BAD), ("engine/x/src/range_good.cpp", RANGE_GOOD), ("engine/x/src/tls_bad.cpp", TLS_BAD), ("engine/x/src/tls_string_bad.cpp", TLS_STRING_BAD), ("engine/x/src/tls_good.cpp", TLS_GOOD),
                          ("engine/x/tests/stand_in.cpp", STAND_IN_BAD), ("engine/x/src/stand_in.cpp", STAND_IN_BAD), ("tools/y/stand_in.py", STAND_IN_PY),
                          ("tools/y/git_bad.py", GIT_BAD_PY), ("tools/y/git_good.py", GIT_GOOD_PY), ("engine/x/tests/git_bad.cmake", GIT_BAD_CMAKE),
                          ("engine/x/tests/git_good.cpp", GIT_GOOD_CPP), ("engine/x/src/git.cpp", GIT_SRC_CPP), ("engine/x/tests/csharp_bad.cpp", CSHARP_BAD), ("engine/x/tests/csharp_good.cpp", CSHARP_GOOD), ("engine/x/tests/dev_bad.cpp", DEVICE_BAD), ("engine/x/tests/dev_good.cpp", DEVICE_GOOD), ("engine/test/include/jage/test/rhi.hpp", DEVICE_BAD),
                          ("engine/editor/src/direct_bad.cpp", EDITOR_WRITE_BAD), ("engine/editor/src/direct_good.cpp", EDITOR_WRITE_GOOD), ("engine/editor/src/session.cpp", EDITOR_WRITE_ALLOWED_RAW),
                          ("docs/api/components.md", "| aspect | f32 | width (Unity's Camera.aspect) |\n| community | u8 | the opportunity count |\n"
                           "| `shadergraph` | shadergraph | convert a Unity shader graph |\n")):
            (base / rel).parent.mkdir(parents=True, exist_ok=True)
            (base / rel).write_text(text, encoding="utf-8")
        got = scan(base, True)
    where = lambda text, shift=0: [n + shift for n, line in enumerate(text.split("\n"), 1) if "// FLAG" in line]
    note = "a timing bound checked by hand (jage::test::timing_bound, timing_holds or hang_guard, or an entry with its reason in tools/gates/time_bounds_allow.txt)"
    want = [f"tests/x/Calls.cs:2: {COUNTER_NOTE}", f"engine/x/tests/fixtures/crate.mat:1: {UNITY_NOTE}", f"tools/y/seeds/scene.txt:1: {UNITY_NOTE}", "a.md:1: em or en dash", "engine/build/src/x.cpp:1: em or en dash", "engine/build/src/x.cpp:3: deferral word",
            "docs/api/components.md:1: Unity in the engine's surface docs", "engine/e.cpp:1-3: comment block of 3 lines (limit 2)",
            "engine/build/src/x.cpp:5-7: comment block of 3 lines (limit 2)"]
    want += [f"engine/build/tests/named.cpp:{n}: {note}" for n in sorted(where(NAMED_BAD) + [5])]
    want += [f"engine/x/src/probe.cpp:{n}: {note}" for n in where(TIMING_BAD, 1)]
    want += [f"engine/x/tests/bad.cpp:{n}: {note}" for n in where(TIMING_BAD)]
    want += [f"engine/x/tests/named.cpp:{n}: {note}" for n in where(NAMED_BAD)]
    waits = "a wait for a state counted in sleeps before a check (jage::test::HangDeadline, or an entry with its reason in tools/gates/time_bounds_allow.txt)"
    want += [f"engine/x/tests/sleeps.cpp:{n}: {waits}" for n in where(SLEEPS_BAD)]
    want += [f"tools/y/bound.cpp:{n}: {note}" for n in sorted(where(NAMED_BAD) + [5])]
    want += [f"engine/x/tests/run.cmake:{n}: {note}" for n in (1, 4, 10, 14, 21, 24)] + [f"tools/y/check.py:{n}: {note}" for n in (2, 3, 5)]
    want += ["tools/gates/time_bounds_allow.txt: `engine/x/tests/named.cpp | JAGE_CHECK(gone_ms < 1);` names no bound of the tree"]
    draws = "random draws in two arguments of one call (unspecified order: name each draw first)"
    want += [f"engine/x/src/draws.cpp:{n}: {draws}" for n in (2, 3, 5, 6, 11, 12, 16)]
    want += ["engine/x/src/registry_bad.hpp:1: a private registration class (jage/core/registry.hpp, JAGE_REGISTER)",
             "engine/x/src/registry_bad.hpp:2: a private token-paste pair (jage/core/concat.hpp)"]
    ranges = "range-for over a call on a function's result (a temporary dies before the loop: name it first)"
    want += [f"engine/x/src/range_bad.cpp:{n}: {ranges}" for n in where(RANGE_BAD)]
    want += [f"engine/x/src/tls_bad.cpp:{n}: {TLS_NOTE}" for n in where(TLS_BAD)]
    want += [f"engine/x/src/tls_string_bad.cpp:{n}: {TLS_STRING_NOTE}" for n in where(TLS_STRING_BAD)]
    want += [f"engine/x/tests/csharp_bad.cpp:{n}: {CSHARP_NOTE}" for n in (2, 5, 7, 8)]
    want += [
        "engine/x/tests/dev_bad.cpp:2: private graphics-device test helper (use jage::test::require_graphics_device, require_native_backend or create_native_device)",
        "engine/x/tests/dev_bad.cpp:3: private available_backends() null scan (use jage::test::has_native_backend, require_native_backend or create_native_device)",
        "engine/x/tests/dev_bad.cpp:6: private graphics-device test helper (use jage::test::require_graphics_device, require_native_backend or create_native_device)",
        "engine/x/tests/dev_bad.cpp:10: private JAGE_REQUIRE_VULKAN check (use jage::test::graphics_device_declared or jage::test::vulkan_required)",
        "engine/x/tests/dev_bad.cpp:11: unconditional graphics-device skip (use jage::test::require_graphics_device or jage::test::create_native_device)",
    ]
    want += [f"engine/x/tests/git_bad.cmake:{n}: {GIT_NOTE}" for n in (2, 3)]
    no_eu = "shell stand-in without `set -eu` right after its first line (manual 01, \"Stand-in scripts\")"
    unguarded = lambda e: f"a cp, rm or mv of a stand-in expands ${e} unguarded: write ${{name:?}} so an empty or missing value stops it"
    want += [f"engine/x/tests/stand_in.cpp:2: {no_eu}", f"engine/x/tests/stand_in.cpp:3: {unguarded('d')}", f"engine/x/tests/stand_in.cpp:4: {unguarded('(')}",
             f"tools/y/git_bad.py:1: {GIT_NOTE}", f"tools/y/stand_in.py:5: {unguarded('work')}", f"tools/y/stand_in.py:5: {no_eu}"]
    want += [f"engine/editor/src/direct_bad.cpp:{n}: {EDITOR_WRITE_NOTE}" for n in where(EDITOR_WRITE_BAD)]
    want += [f"engine/editor/src/session.cpp:{n}: {EDITOR_WRITE_NOTE}" for n in where(EDITOR_WRITE_ALLOWED_RAW)]
    # another program's tree without engine/: its own sources get the block rule, its build tree and worktrees still do not
    with temp_dir("style-lint-other") as tmp:
        other = pathlib.Path(tmp)
        for rel, text in (("tool/src/app/data.hpp", "// one\n// two\n// three\nint h;\n"), ("tests/crate.mat", "Material:\n"), ("tests/t.cpp", "// one\n// two\nint t;\n"),
                          ("build/gen.hpp", "// one\n// two\n// three\n"), ("tests/Calls.cs", count), (".claude/worktrees/x/tool/w.cpp", "// one\n// two\n// three\n")):
            (other / rel).parent.mkdir(parents=True, exist_ok=True)
            (other / rel).write_text(text, encoding="utf-8")
        got_other = scan(other, False)
        # the same tree with its engine's checkout as engine/: nothing of the engine is read, its own sources as before
        for rel, text in (("engine/.git", "gitdir: elsewhere\n"), ("engine/engine/x/tests/bad.cpp", TIMING_BAD), ("engine/engine/e.cpp", "// one\n// two\n// three\nint e;\n"), ("engine/a.md", f"one {dash} two\n")):
            (other / rel).parent.mkdir(parents=True, exist_ok=True)
            (other / rel).write_text(text, encoding="utf-8")
        got_module = scan(other, False)
    want_other = ["tool/src/app/data.hpp:1-3: comment block of 3 lines (limit 2)"]
    ok = got == want and got_other == want_other and got_module == want_other
    print("style_lint self-test " + ("passed" if ok else f"FAILED: {got} against {want}; another tree: {got_other} against {want_other}, with its engine: {got_module}"))
    return ok


if "--self-test" in sys.argv[1:]:
    sys.exit(0 if self_test() else 1)
root, ONLY = gate_args.parse(sys.argv[1:], root)
found = gate_args.keep(scan(root, root == ENGINE), ONLY)
for line in found:
    print(line)
sys.exit(1 if found else 0)
