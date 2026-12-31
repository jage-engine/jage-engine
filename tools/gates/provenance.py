#!/usr/bin/env python3
"""Provenance gate: every shader function and every formula file says where its method comes from (manual 01, "Provenance").

A source line is a comment that ends with `source: <key>[, <key> ...]`, a key of docs/licensing/sources.json, or with
`own, manual <NN> "<section>"` as its last part for a method of JAGE's own, whose reason that section or list entry of the manual gives:
  // source: demers2004
  // source: vulkan-spec, own, manual 10 "Cube textures"
FUNCTIONS are the files where each function and each property that computes something needs one: in the comment block above it, in its own
text, or once in the comment block that opens the file for all of its functions. FILES are the files that need one for the whole file, above
their first line of code; a line on one function of such a file is checked and covers that function alone. What has none yet stands in
tools/internal/provenance.tsv, which never leaves our tree: path, function (or `(file)`) and count. A function or file the baseline does not
hold fails, so new code brings its source. Fewer pass with a note, and --update writes the lower counts; it never raises one and never adds
a row. What moved or got another name keeps its row by --move: it reads the tree before the move from git (HEAD, or --move=<commit>) and
carries a row over where the code is the same but for comments, strings, preprocessor lines and the function's own name and stands at its old
place no more, with a source line or without. A tree without the baseline ends with exit 2.
A key the registry lacks, an entry no line names, an entry that is not complete and a section the manual lacks fail as well.
No comment, string or page may say that a number, curve, rule or behaviour was taken from another engine: CLAIMS names the forms, ALLOWED
what names and takes nothing, and tools/internal/provenance-claims.tsv counts the lines that are left by path and kind. More of them fail.
Usage: provenance.py [--root <tree>] [<file or folder> ...] (tools/gates/gate_args.py), --update [--reason "<why a count goes up>"],
--move[=<commit>], --list (every source line with its place), --claims (every claim line with its kind), --summary (functions and files per
state, lines per kind of source and per kind of claim) or --self-test."""
import bisect, collections, fnmatch, json, os, pathlib, re, subprocess, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "ci"))
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_git import isolated_git  # noqa: E402
from test_temp import temp_dir  # noqa: E402
import gate_args  # noqa: E402

ENGINE = pathlib.Path(__file__).resolve().parents[2]
REGISTRY, BASELINE = "docs/licensing/sources.json", "tools/internal/provenance.tsv"
FUNCTIONS = ("engine/shaders/library/*.slang", "engine/editor/shaders/*.slang", "engine/assets/src/textures/cube.cpp",
             "csharp/Jage.Runtime/Maths.cs", "csharp/Jage.Runtime/Matrices.cs")
FILES = ("engine/core/src/chunk_store.cpp", "engine/renderer/src/*.cpp", "engine/renderer/src/*.hpp", "engine/shadergraph/src/*.cpp", "engine/shadergraph/src/*.hpp",
         "engine/ui/src/document.cpp", "engine/ui/src/layout.cpp", "engine/ui/src/text_layout.cpp", "csharp/Jage.Runtime/*.cs")
FOLDERS = ("engine/shaders/library", "engine/editor/shaders", "engine/assets/src/textures", "engine/core/src", "engine/renderer/src", "engine/shadergraph/src", "engine/ui/src", "csharp/Jage.Runtime")
WHOLE = "(file)"
# kind -> the fields an entry of it needs besides kind and title
KINDS = {"paper": ("author", "year", "where"), "standard": ("url",), "code": ("author", "url", "licence", "notice"), "documentation": ("url", "read")}
FIELDS = {"kind", "title", "author", "year", "where", "url", "licence", "notice", "read", "private"}  # private: why nobody outside can read it
# a source is something the public can read, never a look at another product: its files, its packages or what it was seen to do
REFUSED = re.compile(r"(?i)\bmeasur|\bcaptur|\bdecompil|com\.unity\.|\.(hlsl|cginc|shader)\b")
KEY = re.compile(r"[a-z][a-z0-9]*(?:-[a-z0-9]+)*")
OWN = re.compile(r'(?:^|, )own, manual (\d\d) "([^"]+)"$')
SOURCE = re.compile(r"(?:^|[\s(])source: (.+?)\)?\.?\s*$")
COMMENT = re.compile(r"//([^\n]*)")
ENTRY = re.compile(r"\s*- ([^:(]+?)(?: \(|:)")
BLANKED = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])+\'|^[ \t]*#(?:[^\n]*\\\n)*[^\n]*', re.S | re.M)
NO_FUNCTION = {"if", "for", "while", "switch", "return", "else", "do", "catch", "using", "lock", "foreach", "fixed", "layout", "register"}
NO_METHOD = {"Equals", "GetHashCode", "ToString", "operator==", "operator!="}  # what C# asks of a value type
SCOPE = re.compile(r"\b(?:struct|class|interface|namespace|enum|union|extension|cbuffer|record)\b")
# a name before its parameters, generic ones between them (`sample<let V : uint>(`)
NAMED = re.compile(r"(operator\s*[^\s\w(]+|[A-Za-z_]\w*)\s*(?:<(?:[^<>()]|<[^<>()]*>)*>\s*)?\(")
# what is computed when it is read: a type and a name before `=>` or before accessors
PROPERTY = re.compile(r"[\w>?\]]\s+([A-Za-z_]\w*)\s*$")
ACCESSOR = re.compile(r"\{\s*(?:readonly\s+)?(?:get|set|init)\b(?!\s*;)")

DIRECTIVE = re.compile(r"\s*#\s*(\w+)")


def blanked(text):
    """The text with comments, strings and preprocessor lines as spaces: every offset and line stays. Where the first branch of an #if opens
    or closes a brace alone, its other branches are spaces as well, since they do it a second time."""
    words = {}

    def blank(m):
        word = DIRECTIVE.match(m.group(0))
        if word:
            words[text.count("\n", 0, m.start())] = word.group(1)
        return re.sub(r"[^\n]", " ", m.group(0))

    lines = BLANKED.sub(blank, text).split("\n")
    depth, groups = 0, []
    for n, line in enumerate(lines):
        word = words.get(n, "")
        if word in ("if", "ifdef", "ifndef"):
            groups.append([depth, False])
        elif word in ("else", "elif") and groups:
            groups[-1][1] |= depth != groups[-1][0]
        elif word == "endif" and groups:
            groups.pop()
        if any(second for _, second in groups):
            lines[n] = " " * len(line)
        else:
            depth += line.count("{") - line.count("}")
    return "\n".join(lines)


def functions(text):
    """(name, start, end) of every function with a body, methods and properties among them; one inside another belongs to the outer one."""
    code, found, start, i = blanked(text), [], 0, 0

    def head_of(end):
        head = code[start:end]
        begin = start + len(head) - len(head.lstrip())
        plain = re.sub(r"\[[^\[\]]*\]", lambda m: " " * len(m.group(0)), head)
        m = NAMED.search(plain)
        if not m and (code[end] == "=" or ACCESSOR.match(code, end)):
            m = PROPERTY.search(plain)
        if not m or m.group(1) in NO_FUNCTION or "=" in plain[:m.start()] or SCOPE.search(plain[:m.start()]):
            return None
        return re.sub(r"\s+", "", m.group(1)), begin

    while i < len(code):
        c = code[i]
        arrow = c == "=" and code.startswith("=>", i)
        if c == "{" or arrow:
            head = head_of(i)
            if head is None:
                i += 2 if arrow else 1
                start = start if arrow else i
                continue
            depth, j = 0, i
            while j < len(code):
                depth += (code[j] in "{(") - (code[j] in "})")
                j += 1
                if depth == 0 and (code[j - 1] == ";" if arrow else code[j - 1] == "}"):
                    break
            found.append((head[0], head[1], j))
            i = start = j
            continue
        if c in ";}":
            start = i + 1
        i += 1
    return found


def source_of(comment):
    """(keys, own section or None) of a comment's source line, or None: prose after the word is no source line and covers nothing."""
    m = SOURCE.search(comment)
    if not m:
        return None
    value = m.group(1)
    own = OWN.search(value)
    keys = [k for k in (value[:own.start()] if own else value).split(", ") if k]
    return (keys, own.groups() if own else None) if all(KEY.fullmatch(k) for k in keys) else None


def lines_of(text):
    """[(line number, keys, own)] of every source line of a file."""
    return [(n, *s) for n, line in enumerate(text.split("\n"), 1) for m in [COMMENT.search(line)] if m for s in [source_of(m.group(1))] if s]


def opening(lines, plain=("//",)):
    """The number of lines that open the file and start as one of `plain`."""
    n = 0
    while n < len(lines) and lines[n].lstrip("\ufeff").startswith(plain):
        n += 1
    return n


def covered(text):
    """Whether a source line above the first line of code covers the file; includes, usings and empty lines may stand between."""
    lines = [l or "//" for l in text.split("\n")]
    end = opening(lines, ("//", "#", "using "))
    return any(n <= end for n, _, _ in lines_of(text))


def unnamed(text):
    """(name, start, end) of the functions of a file without a source line, in order."""
    lines = text.split("\n")
    sourced = {n for n, _, _ in lines_of(text)}
    if any(n <= opening(lines) for n in sourced):
        return []
    left = []
    for name, begin, end in functions(text):
        if name in NO_METHOD:
            continue
        first, last = text.count("\n", 0, begin) + 1, text.count("\n", 0, end) + 1
        while first > 1 and lines[first - 2].lstrip().startswith(("//", "[")):
            first -= 1
        if not any(first <= n <= last for n in sourced):
            left.append((name, begin, end))
    return left


def bodies(rel, text, every=False):
    """(name, code) of what names no source in a file (`every`: of all), the functions or the file itself: the code as a move or a new name leaves it."""
    code = blanked(text)
    if matches(rel, FUNCTIONS):
        found = [f for f in functions(text) if f[0] not in NO_METHOD] if every else unnamed(text)
        return [(name, re.sub(rf"\b{re.escape(name)}\b", "_", " ".join(code[begin:end].split()))) for name, begin, end in found]
    return [] if covered(text) and not every else [(WHOLE, " ".join(code.split()))]


def matches(rel, globs):
    return any(fnmatch.fnmatchcase(rel, g) for g in globs)


def scan(root, only):
    """({(path, function or WHOLE): count}, [(path, line, keys, own)], number of files read, functions read, files it cannot read)."""
    missing, named, files, count, unread = collections.Counter(), [], 0, 0, []
    for folder in FOLDERS:
        for here, dirs, names in os.walk(root / folder):
            dirs[:] = gate_args.walk_dirs(root, here, dirs)
            for name in sorted(names):
                rel = (pathlib.Path(here) / name).relative_to(root).as_posix()
                each = matches(rel, FUNCTIONS)
                if not (each or matches(rel, FILES)) or not gate_args.kept(rel, only):
                    continue
                text = (root / rel).read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n")
                files += 1
                found = lines_of(text)
                named += [(rel, *f) for f in found]
                if each:
                    code = blanked(text)
                    if code.count("{") != code.count("}"):
                        unread.append(f"{rel}: the braces do not balance, so the functions of this file were not read")
                    count += len(functions(text))
                    missing.update((rel, name) for name, _, _ in unnamed(text))
                elif not covered(text):
                    missing[rel, WHOLE] = 1
    return missing, named, files, count, unread


def sections(root, number):
    """The headings of a manual chapter and the subjects of its list entries (`- Cube textures (...): ...`)."""
    lines = [l for f in sorted((root / "docs/manual").glob(f"{number}-*.md")) for l in f.read_text(encoding="utf-8").split("\n")]
    return {l.lstrip("#").strip() for l in lines if l.startswith("#")} | {m.group(1) for l in lines for m in [ENTRY.match(l)] if m}


def check_registry(root, registry, named, whole):
    bad, headings = [], {}
    for key, e in registry.items():
        where = f"{REGISTRY}: {key}"
        if not KEY.fullmatch(key) or key == "own":
            bad.append(f"{where}: a key is small letters, digits and single hyphens")
        lacks = [f for f in ("title", *KINDS.get(e.get("kind"), ())) if not e.get(f)]
        if e.get("kind") not in KINDS:
            bad.append(f"{where}: kind is one of {', '.join(KINDS)}")
        elif lacks:
            bad.append(f"{where}: {e['kind']} needs {', '.join(lacks)}")
        if set(e) - FIELDS:
            bad.append(f"{where}: unknown field {', '.join(sorted(set(e) - FIELDS))}")
        if not e.get("private") and REFUSED.search(" ".join(str(v) for v in e.values())):
            bad.append(f"{where}: names a file, a package or a look at another product, which is no public source")
        if e.get("notice") and not (root / e["notice"]).is_file():
            bad.append(f"{where}: the notice {e['notice']} is missing")
    if list(registry) != sorted(registry):
        bad.append(f"{REGISTRY}: the keys are not sorted")
    used = {k for _, _, keys, _ in named for k in keys}
    if whole:
        bad += [f"{REGISTRY}: {k}: no source line names it" for k in registry if k not in used]
    for rel, line, keys, own in named:
        bad += [f"{rel}:{line}: {k} is no key of {REGISTRY}" + (', and own needs `own, manual <NN> "<section>"`' if k == "own" else "") for k in keys if k not in registry]
        if own:
            if own[0] not in headings:
                headings[own[0]] = sections(root, own[0])
            if own[1] not in headings[own[0]]:
                bad.append(f'{rel}:{line}: manual {own[0]} has no section "{own[1]}"')
    return bad


def read_baseline(path):
    rows = (l.split("\t") for l in path.read_text(encoding="utf-8").splitlines() if l and not l.startswith("#")) if path.exists() else ()
    return {(p, name): int(count) for p, name, count in rows}


def write_baseline(path, counts):
    path.write_bytes(("# path, function and count of what names no source yet; written by provenance.py --update, which only lowers\n"
                      + "".join(f"{p}\t{name}\t{n}\n" for (p, name), n in sorted(counts.items()))).encode("utf-8"))


def git(root, *args):
    """What git prints for the tree at `root`, or None where it fails."""
    try:
        done = subprocess.run(["git", *args], cwd=root, capture_output=True)
    except OSError:
        return None
    return done.stdout.decode("utf-8", errors="replace").replace("\r\n", "\n") if done.returncode == 0 else None


def carried(root, commit, missing, named, baseline):
    """The baseline with each row of the tree of `commit` at the place its code has now, and what moved: [((path, name), (path, name))].
    A row is free only where its code stands no more, with a source line or without, and a new place with a source line takes it first."""
    def now(rel, every=False):
        return collections.Counter(bodies(rel, (root / rel).read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n"), every) if (root / rel).is_file() else [])

    def then(rel, every=False):
        return collections.Counter(bodies(rel, git(root, "show", f"{commit}:./{rel}") or "", every))

    rows, moves, left = collections.Counter(baseline), [], collections.defaultdict(list)
    fewer = {k: held - missing.get(k, 0) for k, held in baseline.items() if missing.get(k, 0) < held}
    more = {k: n - baseline.get(k, 0) for k, n in missing.items() if n > baseline.get(k, 0)}
    for rel in sorted({path for path, _ in fewer}):
        for (name, code), n in sorted((then(rel) - now(rel, True)).items()):
            left[code] += [(rel, name)] * min(n, fewer.get((rel, name), 0))
    for rel in sorted({path for path, *_ in named}):
        sourced = now(rel, True) - now(rel)
        if any(code in left for _, code in sourced):
            for (_, code), n in (sourced - then(rel, True)).items():
                del left[code][max(0, len(left[code]) - n):]
    for rel in sorted({path for path, _ in more}):
        for (name, code), n in sorted((now(rel) - then(rel)).items()):
            for _ in range(min(n, more.get((rel, name), 0), len(left[code]))):
                old, new = left[code].pop(0), (rel, name)
                rows[old] -= 1
                rows[new] += 1
                moves.append((old, new))
    return {k: n for k, n in rows.items() if n > 0}, moves


def judge(missing, baseline, only):
    """(failures, notes)"""
    bad, notes = [], []
    for (path, name), now in sorted(missing.items()):
        held = baseline.get((path, name), 0)
        if now > held:
            what = "no source line" if name == WHOLE else f"{name}: no source line" + (f" on {now} functions of that name, the baseline holds {held}" if held else "")
            bad.append(f"{path}: {what} (`// source: <key of {REGISTRY}>` or `// source: own, manual <NN> \"<section>\"`; manual 01, \"Provenance\")")
    for (path, name), held in sorted(baseline.items()):
        if missing.get((path, name), 0) < held and gate_args.kept(path, only):
            notes.append(f"{path}: {name}")
    return bad, notes


CLAIMS_BASELINE = "tools/internal/provenance-claims.tsv"
# the other engines by name; in lower case or joined to another word it is a name in code
NAMES_OF = ("Unity", "URP", "HDRP", "Unreal", "UE4", "UE5", "UE 4", "UE 5", "Godot", "CryEngine", "Frostbite", "Bevy", "TextMesh", "Niagara", "Cinemachine")
E = (r"(?:(?<![A-Za-z0-9_])(?:Unity(?: Technologies)?|URP|HDRP|Unreal(?: Engine)?|UE ?[45]|Godot|CryEngine|Frostbite|Bevy|TextMesh ?Pro|Niagara|Cinemachine)"
     r"(?![A-Za-z0-9_]))")
VERSIONED = E + r"(?: \d+(?:\.\w+)*)?"
OWNS = VERSIONED + r"(?:'s|s')"
GAP = r"(?:[\w`.'/+-]+\)? )"
# what may not be named after an engine, then what may not be named after its possessive alone
VALUES = (r"(?:constants?|curves?|formulae?|formulas?|equations?|maths?|values?|numbers?|defaults?|rules?|order|behaviou?r|algorithms?|code|sources?|implementation|tables?"
          r"|weights?|scales?|factors?|offsets?|bias|thresholds?|filters?|kernel|fades?|falloff|attenuation|conventions?|packing|encoding|rounding|clamps?|clip|epsilon|ranges?"
          r"|steps?|limits?|cap|ratios?|coefficients?|way|choices?|cadence|semantics|logic|heuristics?|technique|mapping|layout|lobe|timing|faults?|evaluation|response|blend"
          r"|splat|BRDF|BSDF|global illumination|mip|channels|loop|terms?|hash|uv|composition|split|minimum|maximum)")
OWNED = r"(?:shaders?|pass(?:es)?|library|model|setup|results?|mode|quality|settings|GUIs?)"
VERBS = (r"(?:draws?|drew|reads?|writes?|does|did|has|have|uses?|takes|gives|rounds?|orders|counts|ignores|renders|keeps|clips|tiles|bins|bakes|samples|drops|adds|scales"
         r"|converts|limits|declares|offsets|ships|casts|culls|weights|clamps|flips|evicts|grows|allocates|updates|splits|merges|derives|refuses|lineari[sz]es|packs|fades|blends"
         r"|sorts|skips|stores|computes|applies|starts|stops|returns|treats|accepts|allows|puts|multiplies|divides|assumes|chooses|decides|runs|leaves|holds|cuts|shows?|hides"
         r"|lets|makes|falls|caps|shades|loads|differs|cannot|can|opens|measures|reports|walks|asks|picks|decodes|encodes|passes|remaps|sums|needs|expects|requires|supports"
         r"|wraps|binds|mixes|turns|handles|compiles|fills|resolves|copies|creates|reuses|lists)")
MEASURE = r"(?:[Mm]easur(?:e|ed|es|ing|ement|ements)|[Rr]ecorded|[Oo]bserved|[Dd]ecompil\w*|[Rr]everse[- ]engineer\w*|[Cc]aptured (?:from|in|on|with)|seen in)"
TAKEN = r"(?:[Pp]orted|[Cc]opied|[Tt]aken|[Dd]erived|[Aa]dopted|[Bb]orrowed|[Mm]odell?ed|[Ll]ifted)"
NEAR = r"[^.;|]{0,80}?"
# kind -> why a line of it is refused, and the expressions searched in a sentence whose `code spans` are blanked
CLAIMS = {
    "measured": ("says something was measured or observed on another engine",
                 rf"{E}{NEAR}\b{MEASURE}\b|\b{MEASURE}\b{NEAR}{E}", rf"\b[Rr]ead (?:from|off|out of) (?:the |a |an )?(?:[\w'-]+ ){{0,2}}?{E}",
                 r"\b(?:[Mm]easured|[Cc]opied|[Tt]aken|[Pp]orted|[Dd]erived|[Ll]ifted|[Rr]ead) (?:from|in|off|on|against) (?:[\w'-]+ ){0,4}?"
                 r"(?:(?:release|reference|original) (?:player|build)\b|(?:another|the other) engine\b)"),
    "copied": ("says something matches, follows or comes from another engine",
               rf"\b(?:[Mm]atch(?:es|ed|ing)?|[Ff]ollow(?:s|ed|ing)?|[Mm]irror(?:s|ed|ing)?|[Pp]arity|[Bb]ehav(?:e|es|ed|ing)|[Rr]eproduc\w+|[Ee]mulat\w+|[Mm]imic\w*|[Cc]ompar\w+|[Aa]gainst)\b[^.;|]{{0,40}}?{E}",
               rf"\b{TAKEN}\b (?:over )?(?:from|on|after) [^.;|]{{0,30}}?{E}|\b(?:[Ff]rom|[Aa]fter) (?:the |a |an )?(?:[\w-]+'s )?{E}|{E}{NEAR}\b{TAKEN} (?:over )?(?:from|off)\b",
               rf"{VERSIONED}(?:'s)? (?:\w+ )?(?:parity|behaviou?r)\b|\b{VALUES} of (?:\w+ and )?{E}|\b(?:values?|defaults?|rules?|order|numbers?|constants?) (?:are|is) {E}|\bthan (?:in |the )?{E}"),
    "as-does": ("gives another engine as the pattern",
                rf"(?<![Ss]uch )(?<![Kk]nown )\b(?:[Aa]s|[Ll]ike|[Ss]ame as)\b (?:(?!such\b){GAP}){{0,3}}?{E}|{E}-(?:like|style|shaped)\b"),
    "value": ("names another engine's constant, curve, formula, default or rule",
              rf"{VERSIONED}(?:'s|s')? (?:{GAP}){{0,3}}?{VALUES}\b", rf"{OWNS} (?:{GAP}){{0,3}}?{OWNED}\b", rf"{OWNS} \d"),
    "behaviour": ("states what another engine does",
                  rf"{VERSIONED}(?:'s)? (?:{GAP}){{0,4}}?{VERBS}\b", rf"{OWNS} (?:{GAP}){{0,2}}?(?:is|are)\b", rf"{VERSIONED}, (?:whose|which)\b"),
    "title": ("gives what follows as another engine's", rf"(?:^|[(;] ?){VERSIONED}: "),
    "version": ("names the version of another engine that was looked at", rf"{E} (?:\d+\.\w+|\d\d\b)|(?<![\w.])6000\.\d+(?:\.\d+\w*)?"),
    "source-file": ("names a file or a function of another engine's source",),
    "record-key": ("cites a key of a record outside the tree", r"(?<![\w.\-/\\%])S\d{1,2}(?:\.\d{1,2})*(?![\w])"),
    "private-source": ("names a source that nobody outside can read",),
}
NAMES_ONLY = {"version", "record-key"}  # read as written, code spans included
NAMELESS = {"measured", "version", "record-key"}  # these can hit a sentence without an engine's name
CLAIM_RULES = [(kind, re.compile(e)) for kind, (_, *expressions) in CLAIMS.items() for e in expressions]
# a comment, a string or a heading that opens with an engine's name
TITLE = re.compile(rf"[\s\"'@$\[({{*-]*{VERSIONED}(?:'s|s'|:) ")
HEADING = re.compile(rf"#+ .*?{E}")
FOREIGN_SOURCE = re.compile(r"\b[A-Z]\w*\.(?:hlsl|hlsli|cginc|shader|usf|ush|compute)\b|\bcom\.unity\.[\w.-]+|\b\w+\.gdshader\b"
                            r"|\b(?:BaseShader|Lit|LitDetail|SimpleLit|Particles?|TerrainLitShader)GUI\b")
FOREIGN_BESIDE = re.compile(r"(?<![\w.])([\w*-]+\.(?:hlsl|cginc|shader|usf|ush|cs|cpp|h))\b")  # beside an engine's name, and no file of this tree
# (a form that names and takes nothing, the reason); it is blanked before the claims are searched
ALLOWED = [(re.compile(e), why) for e, why in (
    (r"\b(?:https?://|docs\.(?:unity3d|unity|unrealengine|godotengine)\.(?:com|org)/)[^\s)\"`]+", "the address of a public page, cited as a source is"),
    (rf"\({E}(?:'s)? `?(?=[\w.]*(?:[A-Z_]|\.\w))[A-Za-z_][\w.<>]*(?:\([\w .,]*\))?`?(?:[, ]+`?[A-Z][\w.]*`?){{0,2}}\)",
     "a counterpart in brackets is a name a reader looks up, as (HumanBodyBones)"),
    (rf"\b{E}: [A-Z]\w*(?:\.\w+)+(?=\.?(?:</\w+>)*\s*$)", "a member after its engine's name and nothing else is a name too"),
    (r"\bUE ?[45](?: |-)(?:Mannequin|style rig)", "the name of a skeleton artists rig to"),
    (rf"\b{E}(?: \d[\d.]*)? [Mm]anual(?:, (?:\"[^\"]*\"|`[^`]*`))+", "a public manual page, cited as the registry cites documentation"),
    (rf"\b(?:[Cc]onverted|[Ii]mported)(?: from)?(?: an?| the)? {E}(?: (?:game|project|prefab|rig|scene|content|asset)s?)?\b",
     "what a user brings to be converted is their data"),
    (r"\bMaterial\.shader\b", "a property of the script surface, no file"),
    (r"\bS3\b(?![.]\d)", "the storage protocol"),
    (r"\bGalaxy S\d+", "a phone's name"),
)]
OTHERS = ("GUI", "6000.", "com.unity.", ".hlsl", ".cginc", ".shader", ".gdshader", ".usf", ".ush", ".compute", "release player", "reference player",
          "original player", "release build", "reference build", "original build", "other engine", "another engine")
KEY_START = re.compile(r"S(?<![A-Za-z0-9_]S)\d")
C_FAMILY = (".cpp", ".hpp", ".h", ".c", ".mm", ".m", ".inl", ".inc", ".cs", ".slang")
TOKENS = {
    "c": re.compile(r'//[^\n]*|/\*.*?\*/|R"([^()\\ \n]{0,16})\(.*?\)\1"|\$?@\$?"(?:""|[^"])*"|""".*?"""|"(?:\\.|[^"\\\n])*"'
                    r"|(?<![0-9A-Fa-f])'(?:\\[^\n']{1,8}|[^'\\\n])'", re.S),
    "py": re.compile(r'#[^\n]*|"""(?:\\.|[^\\])*?"""|' r"'''(?:\\.|[^\\])*?'''|" r'"(?:\\.|[^"\\\n])*"|' r"'(?:\\.|[^'\\\n])*'", re.S),
    "cmake": re.compile(r'#\[(=*)\[.*?\]\1\]|\[(=*)\[.*?\]\2\]|#[^\n]*|"(?:\\.|[^"\\])*"', re.S),
}
PAGES = ("docs/manual/", "docs/guides/")
PARAGRAPH = re.compile(r"\s*(?:#|\||[-*+] |\d+\. |```)")  # what starts anew on a page
SENTENCE = re.compile(r"(?<=[.!?])\s+(?=[\"'`(\[*]*[A-Z])|\||\n[ \t]*(?=\n)")
MARKER = re.compile(r"(?m)^[ \t]*(?://+[!<]?|#+|/\*+!?|\*(?=\s|$))|\*+/")  # what opens and closes a comment and each of its lines
CODE_SPAN = re.compile(r"`[^`\n]*`")
# generated, and the gate, which is made of these forms
UNREAD = ("docs/api", "tools/gates/provenance.py")


def family(rel):
    """How the claims of a file are read, or None for a file that is not read."""
    if rel.endswith(C_FAMILY):
        return "c"
    if rel.endswith(".py"):
        return "py"
    if rel.endswith(".cmake") or rel.rsplit("/", 1)[-1] == "CMakeLists.txt":
        return "cmake"
    return "md" if rel.endswith(".md") and rel.startswith(PAGES) else None


def marks_of(text):
    """The places of a text where a claim could be, in order."""
    found = [m.start() for m in KEY_START.finditer(text)]
    for word in NAMES_OF + OTHERS:
        at = text.find(word)
        while at >= 0:
            found.append(at)
            at = text.find(word, at + 1)
    return sorted(found)


def pieces(kind, text):
    """(start, end) of every block of comment lines, every string with what is joined to it, or every paragraph of a page."""
    if kind == "md":
        block, start, at = [], 0, 0
        for line in text.split("\n"):
            if block and (not line.strip() or PARAGRAPH.match(line) or block[0].lstrip()[:1] in "#|`"):
                yield start, at - 1
                block = []
            if line.strip():
                start = start if block else at
                block.append(line)
            at += len(line) + 1
        if block:
            yield start, at - 1
        return
    start, end, lead = -1, 0, False
    for m in TOKENS[kind].finditer(text):
        at = m.start()
        comment = text[at] in "/#"
        gap = text[end:at] if start >= 0 and comment == lead else "-"
        if gap.strip() or comment and gap.count("\n") != 1:
            if start >= 0:
                yield start, end
            start = at
        end, lead = m.end(), comment
    if start >= 0:
        yield start, end


def claims_of(rel, text, names):
    """{(kind, line): the words} of the claims of one file; `names` are the file names of the tree."""
    found, page = {}, family(rel) == "md"
    marks, k, number, counted = marks_of(text), 0, 1, 0
    if not marks:
        return found
    marks.append(len(text) + 1)
    for where, end in pieces(family(rel), text):
        while marks[k] < where:
            k += 1
        if marks[k] >= end:
            continue
        words = text[where:end]
        number, counted = number + text.count("\n", counted, where), where
        if not page and words.startswith(("//", "/*", "#")):
            words = MARKER.sub(lambda m: " " * len(m.group(0)), words)
        title = (HEADING if page else TITLE).match(words)
        if title:
            found["title", number + words.count("\n", 0, title.end() - 1)] = " ".join(words.split())[:90]
        cuts = [(0, 0), *((m.start(), m.end()) for m in SENTENCE.finditer(words)), (len(words), len(words))]
        for (_, offset), (stop, _) in zip(cuts, cuts[1:]):
            sentence = words[offset:stop]
            if not marks_of(sentence):
                continue
            parts = list(re.finditer(r"\S+", sentence))
            written = flat = " ".join(p.group(0) for p in parts)
            starts, at = [], 0
            for p in parts:
                starts.append(at)
                at += len(p.group(0)) + 1
            base = number + words.count("\n", 0, offset)

            def hit(kind, at, shown):
                there = parts[max(bisect.bisect_right(starts, at) - 1, 0)].start()
                found.setdefault((kind, base + sentence.count("\n", 0, there)), shown)

            for expression, _ in ALLOWED:
                flat = expression.sub(lambda m: re.sub(r"[^ ]", "~", m.group(0)), flat)
            spans = CODE_SPAN.sub(lambda m: "`" + "x" * (len(m.group(0)) - 2) + "`", flat)
            engine = any(word in flat for word in NAMES_OF)
            for kind, expression in CLAIM_RULES:
                if not engine and kind not in NAMELESS:
                    continue
                for m in expression.finditer(flat if kind in NAMES_ONLY else spans):
                    name = re.search(E, m.group(0))  # the line of the engine's name, where the match holds one
                    at = m.start() + (name.start() if name else 0)
                    hit(kind, at, written[max(0, at - 30):at + 50])
            for m in FOREIGN_SOURCE.finditer(flat):
                hit("source-file", m.start(), m.group(0))
            if engine and re.search(E, flat):
                for m in FOREIGN_BESIDE.finditer(flat):
                    if m.group(1) not in names:
                        hit("source-file", m.start(), m.group(1))
    return found


def claim_scan(root, only, registry):
    """{(path, kind): [(line, words)]} of the claims of a tree."""
    private = {key for key, entry in registry.items() if entry.get("private")}
    names, files, found = set(), [], {}
    for here, dirs, entries in os.walk(root):
        dirs[:] = gate_args.walk_dirs(root, here, dirs)
        names.update(entries)
        for name in sorted(entries):
            rel = os.path.join(here, name)[len(os.path.join(root, "")):].replace(os.sep, "/")
            if family(rel) and gate_args.kept(rel, only) and not gate_args.kept(rel, set(UNREAD)):
                files.append(rel)
    for rel in files:
        try:
            text = (root / rel).read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n")
        except OSError:
            continue
        claims = claims_of(rel, text, names)
        if private:
            claims.update({("private-source", line): ", ".join(keys) for line, keys, _ in lines_of(text) if private & set(keys)})
        for (kind, line), words in sorted(claims.items()):
            found.setdefault((rel, kind), []).append((line, words))
    return found


def read_claims(path):
    """({(path, kind): lines}, [reasons why a count went up])"""
    lines = path.read_text(encoding="utf-8").splitlines() if path.exists() else []
    rows = (l.split("\t") for l in lines if l and not l.startswith("#"))
    return {(p, kind): int(count) for p, kind, count in rows}, [l.partition(": ")[2] for l in lines if l.startswith("# raised: ")]


def write_claims(path, counts, reasons):
    path.write_bytes(("# path, kind and lines that still take from another engine; written by provenance.py --update\n"
                      + "".join(f"# raised: {r}\n" for r in reasons)
                      + "".join(f"{p}\t{kind}\t{n}\n" for (p, kind), n in sorted(counts.items()))).encode("utf-8"))


def update_claims(path, found, reason, out):
    """Counts the tree again. A count goes up or a row comes only with a reason, but for the first list."""
    now = {key: len(hits) for key, hits in found.items()}
    old, reasons = read_claims(path)
    raised = sum(n > old.get(key, 0) for key, n in now.items()) if path.exists() else 0
    if raised and not reason:
        write_claims(path, {key: min(now[key], n) for key, n in old.items() if key in now}, reasons)
        out(f'provenance: {raised} claim rows would go up, which --update does only with --reason "<why>"')
    else:
        write_claims(path, now, [*reasons, reason] if raised else reasons)


def judge_claims(found, baseline, only):
    """(failures, notes)"""
    bad, notes = [], []
    for (path, kind), hits in sorted(found.items()):
        held = baseline.get((path, kind), 0)
        if len(hits) > held:
            where = "; ".join(f"line {line} ({words})" for line, words in hits[:5])
            bad.append(f'{path}: {kind}: {len(hits)} lines, the baseline holds {held}; a line of this kind {CLAIMS[kind][0]} (manual 01, "Provenance"): '
                       f"{where}{'; ...' if len(hits) > 5 else ''}")
    for (path, kind), held in sorted(baseline.items()):
        if len(found.get((path, kind), ())) < held and gate_args.kept(path, only):
            notes.append(f"{path}: {kind}")
    return bad, notes


def run(argv, engine=ENGINE, out=print):
    argv, reason = list(argv), None
    for i, a in enumerate(argv):
        if a == "--reason" or a.startswith("--reason="):
            reason = " ".join((a.partition("=")[2] if "=" in a else "".join(argv[i + 1:i + 2])).split())
            del argv[i:i + (1 if "=" in a else 2)]
            break
    flags = {a for a in argv if a in ("--update", "--list", "--claims", "--summary", "--move") or a.startswith("--move=")}
    root, only = gate_args.parse([a for a in argv if a not in flags], engine)
    if reason is not None and (not reason or "--update" not in flags):
        out("provenance: --reason says why --update raises a count, and it is not empty")
        return 2
    move = next((a.partition("=")[2] or "HEAD" for a in sorted(flags) if a.startswith("--move")), None)
    if not (root / REGISTRY).is_file():
        out(f"provenance: {REGISTRY} is missing, so nothing was checked")
        return 2
    try:
        registry = json.loads((root / REGISTRY).read_text(encoding="utf-8"))
    except ValueError as e:
        out(f"{REGISTRY}: {e}")
        return 1
    missing, named, files, count, unread = scan(root, only)
    if files == 0 and only is None:  # a narrowed run may name a page alone
        out(f"provenance: no shader or formula file below {root}, so nothing was checked")
        return 2
    if "--list" in flags:
        for rel, line, keys, own in named:
            out(f"{rel}:{line}: " + ", ".join([*keys, *([f'own, manual {own[0]} "{own[1]}"'] if own else [])]))
        return 0
    if "--summary" in flags:
        whole = sum(n for (_, name), n in missing.items() if name == WHOLE)
        out(f"{files} files, {count} functions read one by one; without a source: {sum(missing.values()) - whole} functions and {whole} files")
        kinds = collections.Counter(registry.get(k, {}).get("kind", "unknown") for _, _, keys, _ in named for k in keys)
        kinds["own"] = sum(own is not None for _, _, _, own in named)
        for kind, n in sorted(kinds.items()):
            out(f"{kind}\t{n} lines")
        claims = claim_scan(root, only, registry)
        out(f"claims: {len({(p, line) for (p, _), hits in claims.items() for line, _ in hits})} lines in {len({p for p, _ in claims})} files")
        for kind in CLAIMS:
            out(f"{kind}\t{sum(len(hits) for (_, k), hits in claims.items() if k == kind)} lines")
        return 0
    if "--claims" in flags:
        for path, line, kind, words in sorted((p, line, k, words) for (p, k), hits in claim_scan(root, only, registry).items() for line, words in hits):
            out(f"{path}:{line}: {kind}: {words}")
        return 0
    file = root / BASELINE
    if ("--update" in flags or move) and only is not None:
        out("provenance: --update and --move cover the whole tree")
        return 2
    if not file.is_file() and not ("--update" in flags and file.parent.is_dir()):
        bad = unread + check_registry(root, registry, named, only is None)
        for line in bad:
            out(line)
        out(f"provenance: {BASELINE} is missing, as in every tree but our own, so only the source lines that stand were checked, not what lacks one")
        return 1 if bad else 2
    if move:
        if git(root, "rev-parse", "--verify", "--quiet", f"{move}^{{commit}}") is None:
            out(f"provenance: --move reads the tree before the move from git, and {move} is no commit there")
            return 2
        rows, moves = carried(root, move, missing, named, read_baseline(file))
        write_baseline(file, rows)
        for old, new in moves:
            out(f"provenance: {old[0]}: {old[1]} is now {new[0]}: {new[1]}")
        if not moves:
            out(f"provenance: nothing in the baseline has moved since {move}")
    if "--update" in flags:
        old = read_baseline(file)
        write_baseline(file, {k: min(n, old[k]) if file.exists() else n for k, n in missing.items() if k in old or not file.exists()})
    claims, list_of_claims = claim_scan(root, only, registry), root / CLAIMS_BASELINE
    if "--update" in flags:
        update_claims(list_of_claims, claims, reason, out)
    bad, notes = judge(missing, read_baseline(file), only)
    claimed, fewer = judge_claims(claims, read_claims(list_of_claims)[0], only)
    bad += unread + check_registry(root, registry, named, only is None) + claimed
    notes += fewer
    for line in bad:
        out(line)
    if notes and not bad:
        out(f"provenance: {len(notes)} baseline rows are too high, lower them with --update")
    return 1 if bad else 0


def claim_self_test(checks):
    """One red case for every kind of claim, the forms that pass and the list that only goes up with a reason."""
    registry = {"amber1999": {"kind": "paper", "title": "On Light", "author": "Ada Amber", "year": 1999, "where": "section 2"},
                "zinc-notes": {"kind": "documentation", "title": "Notes", "url": "https://example.org/notes", "read": "2026-01-02", "private": "a record of our own"}}
    red = {"measured": "// The fade was measured\n// on a Unity build.", "copied": "// The ramp matches Unity.", "as-does": "// The ramp is shaped like Godot.",
           "value": "// The knee is Unity's curve.", "behaviour": "// The first probe wins where URP sorts them.", "title": 'const char* kDoc = "URP\'s opaque "\n    "copy";',
           "version": "// See the page of URP 17.", "source-file": "// As the header LitInput.hlsl.", "record-key": "// the floor (inventory S24.4)",
           "private-source": "// source: zinc-notes"}
    allowed = ("// the humanoid bones (Unity's HumanBodyBones)\n// Snell's law (Unity Manual, \"Refract Node\")\n// a converted Unity project keeps its ids\n"
               "// the UE5 Mannequin names, an S3 bucket behind it\nvoid measured_like_Unity(float unity_SHAr, Material m) { m.shader = 0; }  // Material.shader\n"
               "// the humanoid bones are the ones people know\n")
    with temp_dir("provenance-claims") as tmp:
        base, said = pathlib.Path(tmp).resolve() / "engine", []

        def write(rel, text):
            (base / rel).parent.mkdir(parents=True, exist_ok=True)
            (base / rel).write_text(text if isinstance(text, str) else json.dumps(text), encoding="utf-8")

        def go(*argv):
            said.clear()
            return run(list(argv), base, said.append)

        def check(what, ok):
            checks.append(ok)
            if not ok:
                print(f"provenance self-test FAILED: {what}: {said}")

        def kinds():
            go("--claims")
            return sorted((s.split(": ")[0], s.split(": ")[1]) for s in said)

        held = lambda: read_claims(base / CLAIMS_BASELINE)
        write(REGISTRY, registry)
        write(BASELINE, "")
        write("engine/renderer/src/a.cpp", "// source: amber1999, zinc-notes\nint a() { return 1; }\n")
        check("a source line with a private key is a claim", kinds() == [("engine/renderer/src/a.cpp:1", "private-source")])
        write("engine/renderer/src/a.cpp", "// source: amber1999\nint a() { return 1; }\n" + allowed)
        write("docs/manual/07-x.md", "# X\n\nThe `Unity's curve` is a name, and `unity_SHAr` too.\n\n| Unity | JAGE |\n")
        write("docs/api/y.md", "Unity's curve")
        write(REGISTRY, {"amber1999": registry["amber1999"]})
        check("the forms that name and take nothing pass", kinds() == [] and go() == 0 and said == [])
        write(REGISTRY, registry)
        folder = {"private-source": "engine/renderer/src"}
        for kind, line in red.items():
            write(f"{folder.get(kind, 'engine/x')}/{kind}.cpp", line + "\n")
        write("engine/x/note.py", "# as in the Unity player\n")
        write("docs/manual/08-y.md", "# Y\n\nThe slot was read\nfrom Unity.\n\n## Parity\n\n## Shadows as URP\n")
        write("tools/x.cmake", "# like Unreal\n")
        found = kinds()
        for kind, line in red.items():
            at = 1 + line.split("\n").index(next(l for l in line.split("\n") if "Unity" in l)) if kind == "measured" else 1
            check(f"{kind} is refused", (f"{folder.get(kind, 'engine/x')}/{kind}.cpp:{at}", kind) in found)
        check("pages, Python and CMake are read", {("engine/x/note.py:1", "as-does"), ("docs/manual/08-y.md:4", "measured"), ("docs/manual/08-y.md:8", "title"),
                                                   ("tools/x.cmake:1", "as-does")} <= set(found))
        check("a claim the list does not hold fails", go() == 1 and any(s.startswith("engine/x/copied.cpp: copied: 1 lines, the baseline holds 0") for s in said))
        check("--update writes the first list", go("--update") == 0 and held()[0]["engine/x/copied.cpp", "copied"] == 1 and go() == 0 and said == [])
        write("engine/x/copied.cpp", red["copied"] + "\nint b;\n// It follows URP.\n")
        check("one more line of a kind fails and --update alone does not take it",
              go() == 1 and go("--update") == 1 and "only with --reason" in said[0] and held()[0]["engine/x/copied.cpp", "copied"] == 1)
        check("a reason is not empty and belongs to --update", go("--update", "--reason", " ") == 2 and go("--reason=joined") == 2)
        check("--update takes it with a reason, which the list keeps",
              go("--update", "--reason", "the joined form") == 0 and held() == (held()[0], ["the joined form"]) and held()[0]["engine/x/copied.cpp", "copied"] == 2)
        write("engine/x/copied.cpp", "int b;\n")
        check("fewer pass with a note, and --update lowers without a reason",
              go() == 0 and "too high" in said[0] and go("--update") == 0 and ("engine/x/copied.cpp", "copied") not in held()[0] and held()[1] == ["the joined form"])
        check("--summary counts the kinds", go("--summary") == 0 and "record-key\t1 lines" in said)
        check("generated pages are not read, a narrowed run reads what it is given", go("docs/api") == 0 and go("engine/x/copied.cpp") == 0 and kinds()[0][0].startswith("docs/"))


def self_test():
    paper = {"kind": "paper", "title": "On Light", "author": "Ada Amber", "year": 1999, "where": "section 2"}
    code = {"kind": "code", "title": "Noise", "author": "Zoe Zinc", "url": "https://example.org/noise", "licence": "MIT", "notice": "docs/licensing/noise.txt"}
    slang = ("import a;\n#define F(x) { x\nstruct S { float a; float twice() { return a * 2.0; } };\n// the lobe\n// source: amber1999\nfloat lobe(float x) { return x; }\n"
             "[shader(\"fragment\")]\nfloat4 fsMain(float2 uv : UV) : SV_Target0 {\n    if (uv.x > 0.0) { return 1.0; }\n    return 0.0;\n}\n"
             "float table[2] = { 1.0, 2.0 };\nfloat inside(float x) {\n    return x;  // a straight copy (source: own, manual 07 \"Copies\")\n}\n")
    with temp_dir("provenance") as tmp:
        base = pathlib.Path(tmp).resolve() / "engine"
        said, checks = [], []

        def write(rel, text):
            (base / rel).parent.mkdir(parents=True, exist_ok=True)
            (base / rel).write_text(text if isinstance(text, str) else json.dumps(text), encoding="utf-8")

        def go(*argv):
            said.clear()
            return run(list(argv), base, said.append)

        def check(what, ok):
            checks.append(ok)
            if not ok:
                print(f"provenance self-test FAILED: {what}: {said}")

        shader, formula, maths = "engine/shaders/library/x/a.slang", "engine/renderer/src/b.cpp", "csharp/Jage.Runtime/Maths.cs"
        check("functions of every form are found", [f[0] for f in functions(slang)] == ["twice", "lobe", "fsMain", "inside"]
              and [f[0] for f in functions("namespace N { class M { static int k = F(1); int P => 2; public static float A(float v) => G(v, x => { return x; });\n public static M operator *(M a, M b) { return a; } } }")] == ["P", "A", "operator*"])
        check("a property is a function once it computes something", [f[0] for f in functions("struct V { float x; public V Zero => new(0); public float Auto { get; set; }\n public int Twice { readonly get { return 2; } set { x = value; } }\n"
              " public float this[int i] { get => 1; set { } }\n static Func<int, int> k = a => a + 1; }")] == ["Zero", "Twice", "this"])
        check("generic functions are functions", [f[0] for f in functions("vector<float, 3> pick<let V : uint, let N : int = 4>(float3 a[4]) { return a[V]; }\nT mean<T : IFloat>(T a, T b) where T : IArithmetic { return a; }\n"
              "struct Box<T> { T value; T get<U : IBox<T>>(U u) { return value; } };\nstatic const vector<float, 2> kPair = vector<float, 2>(1.0, 2.0);\nbool operator<(Box<int> a, Box<int> b) { return true; }\n")]
              == ["pick", "mean", "get", "operator<"])
        branches = "#if A\nfloat f(float x) {\n#else\nfloat f(float2 x) {\n#endif\n    return 1.0;\n}\n#ifdef B\nfloat g() { return 1.0; }\n#else\nfloat h() { return 2.0; }\n#endif\nfloat k() { return 3.0; }\n"
        check("branches that share a body do not hide what follows", [f[0] for f in functions(branches)] == ["f", "g", "h", "k"])
        check("a tree without the registry is not clean", go() == 2)
        write(REGISTRY, {"amber1999": paper})
        check("a tree without a file to read is not clean", go() == 2)
        write(shader, slang)
        write(formula, "// plumbing\nint f() { return 1; }\n")
        write(maths, "static class Maths\n{\n    // source: amber1999\n    public static float A(float v) => v;\n    public static float B(float v) => v;\n    public override string ToString() => \"\";\n}\n")
        write("docs/manual/07-x.md", "# X\n\n### Loops\n\n- Copies (`copy`): each value stays.\n")
        check("a tree without the baseline says so and reports no function", go() == 2 and len(said) == 1 and f"{BASELINE} is missing" in said[0] and go("--update") == 2 and go("--move") == 2)
        write(REGISTRY, {})
        check("its source lines are checked all the same", go() == 1 and len(said) == 3 and "amber1999 is no key" in said[0])
        write(REGISTRY, {"amber1999": paper})
        write(BASELINE, "")
        check("a function or a file the baseline does not hold fails", go() == 1 and [s.split(" (`")[0] for s in said]
              == [f"{maths}: B: no source line", f"{formula}: no source line", f"{shader}: fsMain: no source line", f"{shader}: twice: no source line"])
        (base / BASELINE).unlink()
        check("--update writes the first baseline", go("--update") == 0 and go() == 0 and said == [])
        write(shader, slang + "float fresh(float x) { return x * 0.0312; }\n")
        check("a new function without a source fails and --update does not add it", go() == 1 and go("--update") == 1 and len(said) == 1 and said[0].startswith(f"{shader}: fresh: no source line"))
        write(shader, slang + "// source: amber1999\nfloat fresh(float x) { return x * 0.0312; }\n")
        check("a new function with a source passes", go() == 0 and said == [])
        write(shader, slang + "float open(float x) { return x;\n")
        check("a file whose braces do not balance fails", go() == 1 and any(s == f"{shader}: the braces do not balance, so the functions of this file were not read" for s in said))
        write(shader, slang + "float twice(float x) { return x; }\n")
        check("a second function of a held name fails", go() == 1 and "on 2 functions of that name, the baseline holds 1" in said[0])
        write(shader, slang + "// source: the texture of the pass, read once\nfloat fresh(float x) { return x; }\n")
        check("prose is no source line", go() == 1 and len(said) == 1)
        write(shader, "// The whole file.\n// source: amber1999\n" + slang + "float fresh(float x) { return x; }\n")
        check("the opening comment covers every function, and fewer pass with a note", go() == 0 and len(said) == 1 and "2 baseline rows" in said[0])
        check("--update drops what has a source now", go("--update") == 0 and shader not in (base / BASELINE).read_text(encoding="utf-8"))
        write(shader, slang)
        check("a dropped row does not come back", go("--update") == 1 and len(said) == 2)
        write(shader, "// source: amber1999\n" + slang)
        write("engine/renderer/src/c.cpp", "int g() { return 2; }\n")
        check("a new formula file fails", go() == 1 and said[0].startswith("engine/renderer/src/c.cpp: no source line"))
        write("engine/renderer/src/c.cpp", "#include <x>\n\nnamespace n {\n// source: amber1999\nint g() { return 2; }\n}\n")
        check("a line on one function does not cover its file", go() == 1 and len(said) == 1 and said[0].startswith("engine/renderer/src/c.cpp: no source line"))
        write("engine/renderer/src/c.cpp", "#include <x>\n\n// source: amber1999\nnamespace n {\nint g() { return 2; }\n}\n")
        check("a line above the first line of code does", go() == 0 and said == [])
        write("engine/renderer/src/c.cpp", "// source: beryl2001\nint g() { return 2; }\n")
        check("a key without an entry fails", go() == 1 and said == [f"engine/renderer/src/c.cpp:1: beryl2001 is no key of {REGISTRY}"])
        write("engine/renderer/src/c.cpp", "// source: own\nint g() { return 2; }\n")
        check("own without its section fails", go() == 1 and "own needs" in said[0])
        write("engine/renderer/src/c.cpp", "// source: amber1999, own, manual 07 \"Gone\"\nint g() { return 2; }\n")
        check("a section the manual lacks fails", go() == 1 and said == ['engine/renderer/src/c.cpp:1: manual 07 has no section "Gone"'])
        write("engine/renderer/src/c.cpp", "// source: amber1999, zinc-noise\nint g() { return 2; }\n")
        write(REGISTRY, {"amber1999": paper, "zinc-noise": code})
        check("code without its notice fails", go() == 1 and said == [f"{REGISTRY}: zinc-noise: the notice docs/licensing/noise.txt is missing"])
        write("docs/licensing/noise.txt", "MIT\n")
        check("a complete registry passes", go() == 0 and said == [])
        write(REGISTRY, {"amber1999": paper, "zinc-noise": code, "beryl2001": {"kind": "paper", "title": "As measured in another engine", "page": 3}})
        check("an entry that is unsorted, unused, not complete or a look at a product fails", go() == 1 and len(said) == 5 and "needs author, year, where" in said[0] and "unknown field page" in said[1]
              and "no public source" in said[2] and "not sorted" in said[3] and "no source line names it" in said[4])
        write(REGISTRY, {"amber1999": paper, "zinc-noise": code})
        check("named files narrow the check", go(str(base / shader)) == 0 and said == [] and go("--update", str(base / shader)) == 2)
        check("--list and --summary print the lines", go("--list") == 0 and f"{shader}:1: amber1999" in said and f'{shader}:15: own, manual 07 "Copies"' in said and go("--summary") == 0 and "own\t1 lines" in said)
        check("another tree is read with its own lists", run(["--root", str(base)], ENGINE, said.append) == 0)
        with isolated_git():
            commit = lambda: [git(base, *a) for a in (("add", "-A"), ("-c", "user.name=gate", "-c", "user.email=gate@invalid", "-c", "commit.gpgsign=false", "commit", "-q", "-m", "a"))]
            rows = lambda: read_baseline(base / BASELINE)
            git(base, "init", "-q")
            check("--move without a commit says so", go("--move") == 2 and "HEAD is no commit" in said[0])
            glow, dusk, other = "float glow(float x) {\n    return x * 0.25;\n}\n", "float dusk<let N : uint>(float x) { return dusk<N>(x) * 0.5; }\n", "engine/shaders/library/x/z.slang"
            write(shader, glow + dusk + "// source: amber1999\nfloat lit(float x) { return x; }\n")
            write("engine/renderer/src/d.cpp", "#include \"a.hpp\"\n// plain\nint d() { return 4; }\n")
            write(BASELINE, f"{shader}\tglow\t1\n{shader}\tdusk\t1\n{formula}\t{WHOLE}\t1\nengine/renderer/src/d.cpp\t{WHOLE}\t1\n{maths}\tB\t1\n")
            commit()
            held = rows()
            check("the tree before the move is clean, and --move leaves it alone", go() == 0 and go("--move") == 0 and rows() == held and "nothing in the baseline has moved" in said[0])
            write(other, dusk.replace("dusk", "gloam").replace("{ ", "{  // evening\n    "))
            write(shader, glow.replace("glow", "shine") + "// source: amber1999\nfloat lit(float x) { return x; }\n")
            (base / "engine/renderer/src/d.cpp").rename(base / "engine/renderer/src/e.cpp")
            write("engine/renderer/src/e.cpp", "#include \"sub/a.hpp\"\n\nint d() { return 4; }\n")
            check("a moved or renamed function and a moved file fail, and --update does not take them", go() == 1 and len(said) == 3)
            check("--move carries their rows over", go("--move") == 0 and len(said) == 3 and f"{shader}: dusk is now {other}: gloam" in said[0] + said[1] + said[2]
                  and rows() == {(shader, "shine"): 1, (other, "gloam"): 1, (formula, WHOLE): 1, ("engine/renderer/src/e.cpp", WHOLE): 1, (maths, "B"): 1} and go() == 0 and said == [])
            commit()
            write(shader, glow.replace("glow", "beam").replace("0.25", "0.26"))
            check("a changed body is no move", go("--move") == 1 and any("beam: no source line" in s for s in said) and (shader, "beam") not in rows())
            write(shader, glow.replace("glow", "shine") + glow.replace("glow", "copy"))
            check("a copy beside the original is no move", go("--move") == 1 and any("copy: no source line" in s for s in said) and rows()[shader, "shine"] == 1)
            for name in ("shine", "ray"):
                write(shader, glow.replace("glow", "copy") + "// source: amber1999\n" + glow.replace("glow", name))
                check(f"a source line frees no row for a copy ({name})", go("--move") == 1 and any("copy: no source line" in s for s in said) and (shader, "copy") not in rows())
            write(shader, glow.replace("glow", "copy"))
            commit()
            check("an earlier commit is named", go("--move") == 1 and go("--move=HEAD~1") == 0 and rows()[shader, "copy"] == 1 and go() == 0)
    claim_self_test(checks)
    print("provenance self-test " + ("passed" if all(checks) else "FAILED"))
    return 0 if all(checks) else 1


if __name__ == "__main__":
    sys.exit(self_test() if "--self-test" in sys.argv[1:] else run(sys.argv[1:]))
