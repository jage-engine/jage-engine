#!/usr/bin/env python3
"""Internal-names gate: the part of the tree that becomes the open engine names none of our games, tickets, machines, private addresses,
internal services, people or partners (manual 01, "Internal names"). The gate reads three files in tools/internal, which never
leaves the private repository, so this script names nothing itself:
  names.txt     `class: <class> | <reason>`, then `name: <words>` (any case, the words joined or parted by spaces, - or _; a name of
                fewer than seven letters only as a word or a word of an identifier) and `re <needle> ...: <expression>` (as written, `(?i)` for any
                case; searched only where a word holds one of the needles, small letters or digits, or everywhere without one), and
                `allow: <path> | <text the line contains> | <reason>` for a line that may carry its hit
  private.txt   the files and folders that stay out of the open tree and are not checked
  baseline.tsv  the hits that are left: path, class and count
A hit in a path the baseline does not hold, or more hits of a class than it holds, fails. Fewer pass with a note, and --update writes
the lower counts; it never raises one and never adds a path. Every text file and the printable runs of a binary one are read, and every path.
Usage: internal_names.py [--root <tree>] [<file or folder> ...] (tools/gates/gate_args.py), --update, --list (every hit with its line),
--summary (hits and files per class) or --self-test. Another tree given with --root has no baseline and no private
path: every hit but an allowed line fails, which is how an exported open tree is checked.
Every run also holds the pages a package ships against the refuse lines below, so that a hit is said before an engine is packed: the
guides, the game guide of each chapter and the templates. No baseline holds such a hit, and --pages runs this part alone.
--package <folder or archive> [--release] checks what a user gets: an installed engine, a packed one, an export package, or the zip or
JAGE.app a person unpacks (manual 01, "Names in a package"). An archive inside it is opened, and one of a kind that is not read fails.
Its list is tools/internal/package.txt, each line with its reason or ticket after the last |:
  skip: <path pattern>                     files another maker wrote
  closed: <path pattern>                   files no person outside gets, as debug symbols: named and not read, and --release takes none
  refuse: <class> | <expression>           a hit in a package and its pages, as a home folder on Windows, which a test of the tree may make up
  allow: <class> | <text with the hit>     a hit inside this text passes, as an author in a licence; one beside it on the same line does not
  title: <path pattern> | <name>           a public title in type and shader names
  owed: <path pattern> | <class> | <name>  a hit a ticket still removes; --release, the check of a package for users, takes none
Documentation, guides and templates take no title and no owed line; the generated API pages take titles."""
import bz2, collections, fnmatch, gzip, html, io, lzma, os, pathlib, re, sys, tarfile, zipfile
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "ci"))
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402
import gate_args  # noqa: E402

ENGINE = pathlib.Path(__file__).resolve().parents[2]
LISTS = "tools/internal"
WORD_START = r"(?:(?<![A-Za-z0-9])|(?<=[a-z0-9])(?=[A-Z])|(?<=[A-Z])(?=[A-Z][a-z]))"
WORD = re.compile(r"[^\W_]+")
RUN = re.compile(rb"[\t\n\r\x20-\x7e]{8,}")
SHORT = re.compile(rb"\0[\x20-\x7e]{4,7}(?=\0)")  # a short run counts where it is a string of its own
WIDE = re.compile(rb"(?:[\x20-\x7e]\0){4,}")  # the strings of a .NET assembly and of a Windows resource
STREAMS = ((re.compile(rb"\x1f\x8b\x08"), gzip.decompress), (re.compile(rb"BZh[1-9]1AY&SY"), bz2.decompress), (re.compile(rb"\xfd7zXZ\0"), lzma.decompress))
CLOSED = re.compile(rb"\x28\xb5\x2f\xfd|7z\xbc\xaf\x27\x1c|Rar!\x1a\x07|\x04\x22\x4d\x18|MSCF\0\0\0\0")  # zstd, 7z, rar, lz4 and cab
MANIFESTS = ("jage-export.json", "share/jage/engine.json")  # a package of one part holds few files
SEAL = re.compile(r"(?<=<data>)(\s*)(?:[A-Za-z0-9+/]{27}|[A-Za-z0-9+/]{43})=(?=\s*</data>)")  # a checksum in a signed app's list: random letters that spell a word
WRAPPED = re.compile(r"(?:(?:JAGE\.app/)?Contents/Resources/engine|JAGE/engine|JAGE(?=/jage-export\.)|engine)/")
PLAIN_PAGES = ("share/jage/docs/manual/01-a.md", "share/jage/docs/manual/html/01-a.html", "share/jage/docs/guides/01-a.md", "share/jage/templates/a/project.json")
BOMS = ((b"\xff\xfe\0\0", "utf-32-le"), (b"\0\0\xfe\xff", "utf-32-be"), (b"\xff\xfe", "utf-16-le"), (b"\xfe\xff", "utf-16-be"))


def expression(name):
    """A name as an expression: its words joined or parted by up to eight separators, a line break of a comment among them."""
    words = r"[\s_/*#-]{0,8}".join(re.escape(w) for w in name.split())
    if len(re.sub(r"[^A-Za-z]", "", name)) >= 7:
        return "(?i:" + words + ")"
    return WORD_START + "(?i:" + words + r")(?![a-z])"


def read_list(path):
    return [l.strip() for l in path.read_text(encoding="utf-8").splitlines() if l.strip() and not l.startswith("#")]


class Rules:
    def __init__(self, folder):
        terms, self.allowed, current = {}, [], None
        for line in read_list(folder / "names.txt"):
            head, _, value = (p.strip() for p in line.partition(":"))
            kind, *needles = head.split()
            if kind == "class":
                current = value.split("|")[0].strip()
                terms[current] = []
            elif kind in ("name", "re") and current:
                if kind == "name":
                    needles = [max(value.lower().split(), key=len)]
                terms[current].append((needles, expression(value) if kind == "name" else re.sub(r"^\(\?i\)(.*)$", r"(?i:\1)", value)))
            elif kind == "allow" and value.count("|") >= 2:
                self.allowed.append(tuple(p.strip() for p in value.split("|", 2)))
            else:
                sys.exit(f"names.txt: not a class, name, re or allow line: {line}")
        if not terms or not all(terms.values()):
            sys.exit(f"names.txt: {'no class' if not terms else 'a class without a name'}, so nothing was checked")
        self.classes, self.compiled = terms, {}
        private = folder / "private.txt"
        self.private = {l.split("|")[0].strip().rstrip("/") for l in read_list(private)} if private.exists() else set()

    def patterns(self, text):
        """(class, expression) of the lines with a needle in the text and of those without needles: a file is searched for few names."""
        words = "\n".join(set(WORD.findall(text.lower())))
        for kind, terms in self.classes.items():
            used = tuple(t for needles, t in terms if not needles or any(n in words for n in needles))
            if used:
                if used not in self.compiled:
                    self.compiled[used] = re.compile("|".join(used))
                yield kind, self.compiled[used]


def text_of(data):
    for bom, encoding in BOMS:
        if data.startswith(bom):
            return data[len(bom):].decode(encoding, errors="replace")
    if b"\0" in data[:8192]:
        # the zero ends each string: a name is never read out of two neighbours
        return "\0\n".join([m.group(0).decode("ascii") for m in RUN.finditer(data)] + [m.group(0)[1:].decode("ascii") for m in SHORT.finditer(data)] + [m.group(0)[::2].decode("ascii") for m in WIDE.finditer(data)])
    return data.decode("utf-8", errors="replace")


def places_of(pattern, text):
    """(line, match) of every hit, counted on from the hit before: a symbol file holds thousands in hundreds of megabytes."""
    number, at = 1, 0
    for m in pattern.finditer(text):
        number, at = number + text.count("\n", at, m.start()), m.start()
        yield number, m


def scan(root, rules, only, own):
    """{(path, class): [(line, hit)]}, line 0 for the path itself, and the allowed lines no hit used."""
    found, used = collections.defaultdict(list), set()
    allowed = collections.defaultdict(list)
    for i, (path, part, _) in enumerate(rules.allowed):
        allowed[path].append((i, part))
    for folder, dirs, names in os.walk(root):
        here = pathlib.Path(folder)
        dirs[:] = [d for d in gate_args.walk_dirs(root, here, dirs) if d != "__pycache__"]
        for name in sorted(set(names) - {".git"}):
            path = here / name
            rel = path.relative_to(root).as_posix()
            if not gate_args.kept(rel, only) or (own and gate_args.kept(rel, rules.private)) or path.is_symlink():
                continue
            try:
                text = text_of(path.read_bytes())
            except OSError:
                continue
            lines = None
            for kind, pattern in rules.patterns(rel + "\n" + text):
                found_here = [(0, m.group(0)) for m in pattern.finditer(rel)]
                for number, m in places_of(pattern, text):
                    if rel in allowed:
                        lines = lines or text.split("\n")
                        entry = next((i for i, part in allowed[rel] if part in lines[number - 1]), None)
                        if entry is not None:
                            used.add(entry)
                            continue
                    found_here.append((number, " ".join(m.group(0).split())))
                if found_here:
                    found[rel, kind] = found_here
    stale = [f"{p}: allowed line without a hit ({part})" for i, (p, part, _) in enumerate(rules.allowed)
             if own and i not in used and gate_args.kept(p, only)]
    return found, stale


def read_baseline(path):
    rows = (l.split("\t") for l in read_list(path)) if path.exists() else ()
    return {(p, kind): int(count) for p, kind, count in rows}


def write_baseline(path, counts):
    path.write_bytes(("# path, class and count of the hits that are left; written by internal_names.py --update, which only lowers\n"
                    + "".join(f"{p}\t{kind}\t{n}\n" for (p, kind), n in sorted(counts.items()))).encode("utf-8"))


def named(hits):
    """Up to three places of a class in one file."""
    return ", ".join(f"{'path' if n == 0 else 'line ' + str(n)} ({hit})" for n, hit in hits[:3]) + (", ..." if len(hits) > 3 else "")


def judge(found, baseline, only):
    """(failures, notes): a failure names up to three lines of a class that has more hits than the baseline holds."""
    bad, notes = [], []
    for (path, kind), hits in sorted(found.items()):
        held = baseline.get((path, kind), 0)
        if len(hits) > held:
            bad.append(f"{path}: {kind}: {len(hits)} hits, the baseline holds {held}: {named(hits)}")
    for (path, kind), held in sorted(baseline.items()):
        now = len(found.get((path, kind), ()))
        if now < held and gate_args.kept(path, only):
            notes.append(f"{path}: {kind}: {now} hits, the baseline holds {held}")
    return bad, notes


def plain(name):
    """A name without case and separators: Amber Quarry, amber_quarry and AmberQuarry are one."""
    return re.sub(r"[\s_/*#-]+", "", name).lower()


class PackageList:
    def __init__(self, path):
        self.skip, self.closed, self.allow, self.refuse, self.rows = [], [], [], [], []
        for line in read_list(path) if path.exists() else ():
            kind, _, rest = line.partition(":")
            parts = [p.strip() for p in rest.split(" | ")]
            if len(parts) != {"skip": 2, "closed": 2, "refuse": 3, "allow": 3, "title": 3, "owed": 4}.get(kind) or not all(parts):
                sys.exit(f"package.txt: not a skip, closed, refuse, allow, title or owed line: {line}")
            if kind == "skip":
                self.skip.append(parts[0])
            elif kind == "closed":
                self.closed.append((parts[0], parts[1]))
            elif kind == "refuse":
                self.refuse.append((parts[0], re.compile(parts[1])))
            elif kind == "allow":
                self.allow.append((parts[0], parts[1]))
            else:
                if any(fnmatch.fnmatchcase(page, parts[0]) for page in PLAIN_PAGES):
                    sys.exit(f"package.txt: documentation and templates take no {kind} line: {line}")
                self.rows.append((kind, parts[0], "game" if kind == "title" else parts[1], plain(parts[-2]), parts[-1]))


def titles(folder):
    return {name for kind, _, _, name, _ in PackageList(folder / "package.txt").rows if kind == "title"}


def in_engine(name):
    """A packed engine holds its folder as engine/, JAGE.app and the Windows zip deeper, an export package its players as runtime/."""
    wrapped = WRAPPED.match(name)
    return name[wrapped.end():] if wrapped else "player/" + name if name.startswith("runtime/") else name


def opened(rel, data):
    """(path, bytes) of a file, or of what an archive or compressed file holds, to any depth; bytes None for one that is not read."""
    if CLOSED.match(data):
        yield rel, None
        return
    try:
        if data.startswith((b"PK\3\4", b"PK\5\6")):
            with zipfile.ZipFile(io.BytesIO(data)) as archive:
                inner = [(n, archive.read(n)) for n in sorted(archive.namelist()) if not n.endswith("/")]
        elif data[257:262] == b"ustar":
            with tarfile.open(fileobj=io.BytesIO(data)) as archive:
                inner = [(m.name, archive.extractfile(m).read()) for m in archive.getmembers() if m.isfile()]
        else:
            stream = next((unpack for magic, unpack in STREAMS if magic.match(data)), None)
            if stream is None:
                yield rel, data
                return
            inner = [("", stream(data))]
    except Exception:  # damaged, encrypted or of a method Python lacks: each is an archive nobody has read
        yield rel, None
        return
    yield rel, b""
    for name, content in inner:
        yield from opened(f"{rel}/{name}" if name else rel, content)


def package_files(path):
    """(path in the engine's folder, bytes) of an installed engine's folder and of a packed engine or export package, as archive or unpacked."""
    if path.is_dir():
        for folder, dirs, names in os.walk(path):
            dirs.sort()
            for name in sorted(names):
                file = pathlib.Path(folder) / name
                if not file.is_symlink():
                    yield in_engine(file.relative_to(path).as_posix()), file.read_bytes()
        return
    with zipfile.ZipFile(path) as archive:
        for name in sorted(archive.namelist()):
            if not name.endswith("/"):
                yield in_engine(name), archive.read(name)


def inside(part, text, m):
    """Whether the hit lies within `part`: a whole licence can be one line of a JSON file, so its line alone allows nothing."""
    return part in text[max(0, m.end() - len(part)):m.start() + len(part)]


def package_texts(path, package):
    """(path, text) of every file a user gets, what archives hold among them; text None for an archive that is not read."""
    for rel, data in package_files(path):
        if any(fnmatch.fnmatchcase(rel, s) for s in [*package.skip, *(c for c, _ in package.closed)]):
            yield rel, ""
            continue
        for inner, content in opened(rel, data):
            text = None if content is None else text_of(content)
            if text and f"/{inner}".endswith("/_CodeSignature/CodeResources"):
                text = SEAL.sub(r"\1", text)
            yield inner, html.unescape(text) if text and inner.endswith((".html", ".xml")) else text


def pages(root, private, only):
    """(path, first line, text) of the pages a package takes from the tree: the guides, the game guide of each chapter and the templates."""
    from jage_manual import END, START
    for top in ("docs/guides", "docs/manual", "templates"):
        for folder, dirs, names in os.walk(root / top):
            dirs[:] = gate_args.walk_dirs(root, folder, dirs)
            for name in sorted(names):
                path = pathlib.Path(folder) / name
                rel = path.relative_to(root).as_posix()
                if not gate_args.kept(rel, only) or gate_args.kept(rel, private) or path.is_symlink():
                    continue
                text, first = text_of(path.read_bytes()), 0
                if top == "docs/manual":
                    start = ("\n" + text).find("\n" + START)
                    if start < 0:
                        continue
                    end = text.find("\n" + END, start)
                    text, first = text[start:end if end >= 0 else None], text.count("\n", 0, start)
                yield rel, first + 1, text


def refused_pages(root, lists, private, only):
    """What package.txt refuses in a page, with the line in the tree: a package would fail on it hours later."""
    package, bad = PackageList(lists / "package.txt"), []
    for rel, first, text in pages(root, private, only) if package.refuse else ():
        for kind, pattern in package.refuse:
            hits = [(0, m.group(0)) for m in pattern.finditer(rel)]
            hits += [(first + number - 1, " ".join(m.group(0).split())) for number, m in places_of(pattern, text)
                     if not any(k == kind and inside(part, text, m) for k, part in package.allow)]
            if hits:
                bad.append(f"{rel}: {kind}: {len(hits)} hits, which a package refuses: {named(hits)}")
    return bad


def check_package(path, lists, release, out=print):
    if not path.exists() or not (lists / "names.txt").exists():
        out(f"internal_names: {path if not path.exists() else LISTS + '/names.txt'} is missing, so nothing was checked")
        return 2
    rules, package = Rules(lists), PackageList(lists / "package.txt")
    bad, used, files, held, owed, manifest = [], set(), 0, collections.Counter(), collections.Counter(), False
    for rel, text in package_texts(path, package):
        files += 1
        manifest = manifest or rel in MANIFESTS
        closed = next((reason for glob, reason in package.closed if fnmatch.fnmatchcase(rel, glob)), None)
        if closed and release:
            bad.append(f"{rel}: not for a person outside: {closed}")
        elif closed:
            out(f"internal_names: {rel} is not read and not for a person outside: {closed}")
        if text is None:
            bad.append(f"{rel}: an archive this check does not read: ship its files, or name its maker in a skip line")
            text = ""
        places = collections.defaultdict(list)
        for kind, pattern in [*rules.patterns(rel + "\n" + text), *package.refuse]:
            for place, m in [*((0, m) for m in pattern.finditer(rel)), *places_of(pattern, text)]:
                if place and any(k == kind and inside(part, text, m) for k, part in package.allow):
                    continue
                name = plain(m.group(0))
                row = next((i for i, (_, glob, k, n, _) in enumerate(package.rows) if k == kind and n == name and fnmatch.fnmatchcase(rel, glob)), None)
                if row is None:
                    places[kind].append((place, " ".join(m.group(0).split()), ""))
                else:
                    used.add(row)
                    held[package.rows[row][0]] += 1
                    if package.rows[row][0] == "owed":
                        owed[" ".join(m.group(0).lower().split()), package.rows[row][4]] += 1
                    if release and package.rows[row][0] == "owed":
                        places[kind].append((place, " ".join(m.group(0).split()), f", owed by {package.rows[row][4]}"))
        for kind, hits in places.items():
            where = ", ".join(f"{'path' if n == 0 else 'line ' + str(n)} ({hit}{owner})" for n, hit, owner in hits[:3])
            bad.append(f"{rel}: {kind}: {len(hits)} hits: {where}{', ...' if len(hits) > 3 else ''}")
    for line in bad:
        out(line)
    if files < 5 and not manifest:
        out(f"internal_names: {path} holds {files} files, no engine or export package")
        return 2
    for i, (kind, glob, _, name, owner) in enumerate(package.rows):
        if kind == "owed" and i not in used:
            out(f"internal_names: no hit for owed: {glob} | {name} | {owner}; remove the line when no other platform's package has one")
    if owed:
        out("internal_names: owed, so nothing for a person outside: " + ", ".join(f"{name} ({n} hits, {owner})" for (name, owner), n in sorted(owed.items())))
    out(f"internal_names: {files} files of {path.name}, {len(bad)} with a name of ours; {held['title']} hits of public titles, {held['owed']} owed")
    return 1 if bad else 0


def run(argv, engine=ENGINE, out=print):
    if "--package" in argv:
        rest = [a for a in argv if a not in ("--package", "--release")]
        if len(rest) != 1:
            out("internal_names: --package takes one folder or archive, and --release")
            return 2
        return check_package(pathlib.Path(rest[0]), engine / LISTS, "--release" in argv, out)
    flags = {a for a in argv if a in ("--update", "--list", "--summary", "--pages")}
    root, only = gate_args.parse([a for a in argv if a not in flags], engine)
    lists = engine / LISTS
    if not (lists / "names.txt").exists():
        out(f"internal_names: {LISTS}/names.txt is missing, so nothing was checked")
        return 2
    own = root == engine
    rules = Rules(lists)
    refused = refused_pages(root, lists, rules.private if own else (), only)
    if "--pages" in flags:
        for line in refused:
            out(line)
        return 1 if refused else 0
    found, stale = scan(root, rules, only, own)
    if "--list" in flags:
        for (path, kind), hits in sorted(found.items()):
            for number, hit in hits:
                out(f"{path}:{number}: {kind} ({hit})")
        return 0
    if "--summary" in flags:
        for kind in rules.classes:
            out(f"{kind}\t{sum(len(h) for (_, k), h in found.items() if k == kind)} hits\t{sum(k == kind for _, k in found)} files")
        return 0
    file = lists / "baseline.tsv"
    if "--update" in flags:
        if not own or only is not None:
            out("internal_names: --update covers the whole engine tree")
            return 2
        old = read_baseline(file)
        write_baseline(file, {k: len(h) if not file.exists() else min(len(h), old[k]) for k, h in found.items() if not file.exists() or k in old})
    bad, notes = judge(found, read_baseline(file) if own else {}, only)
    bad += refused + stale
    for line in bad:
        out(line)
    if notes and not bad:
        out(f"internal_names: {len(notes)} baseline rows are too high, lower them with --update")
    return 1 if bad else 0


def self_test():
    """Made-up names only: the script itself is part of the open tree."""
    with temp_dir("internal-names") as tmp:
        base = pathlib.Path(tmp).resolve() / "engine"
        files = {
            "tools/internal/names.txt": "class: game | titles\nname: Amber Quarry\nname: Zork\nclass: ticket | keys\nre: \\bQQX-D?\\d+\\b\n"
                                        "class: host | machines\nre: (?i)\\bbox7\\b\nallow: ok.cpp | keep = | a value of the format\n",
            "tools/internal/private.txt": "internal/ | stays private\nnote.md | stays private\n",
            "a.md": "AmberQuarry, amber_quarry and Amber\n// quarry\n", "b.cpp": "int kZorkCount, zork_a, zorkish, azork; // QQX-12, QQX-D3, qqx-4\n",
            "ok.cpp": "keep = \"zork\";\n", "internal/c.md": "Zork\n", "note.md": "Zork\n", "notes.md": "BOX7\n", "zork.txt": "x\n", "clean.md": "amber, quarry\n"}
        for rel, text in files.items():
            (base / rel).parent.mkdir(parents=True, exist_ok=True)
            (base / rel).write_text(text, encoding="utf-8")
        (base / "d.bin").write_bytes(b"\0\1\2/x/Amber Quarry/y\0zork\0")
        (base / "u.cs").write_bytes("Zork\n".encode("utf-16"))
        said = []
        def go(*argv):
            said.clear()
            return run(list(argv), base, said.append)
        checks = []
        def check(what, ok):
            checks.append(ok)
            if not ok:
                print(f"internal_names self-test FAILED: {what}: {said}")
        rc = go()
        check("every hit fails without a baseline", rc == 1 and [s.split(": ")[0] + " " + s.split(": ")[2].split()[0] for s in said]
              == ["a.md 3", "b.cpp 2", "b.cpp 2", "d.bin 2", "notes.md 1", "tools/internal/names.txt 2", "u.cs 1", "zork.txt 1"])
        with open(base / "tools/internal/private.txt", "a", encoding="utf-8") as f:
            f.write("tools/internal | the lists\n")
        check("--update writes the first baseline", go("--update") == 0 and go() == 0 and said == [])
        (base / "clean.md").write_text("Zork\n")
        check("a new path fails and --update does not add it", go() == 1 and go("--update") == 1 and len(said) == 1 and said[0].startswith("clean.md: game: 1 hits, the baseline holds 0"))
        (base / "clean.md").write_text("x\n")
        (base / "b.cpp").write_text("zork zork zork QQX-1\n")
        check("a higher count fails", go() == 1 and len(said) == 1 and said[0].startswith("b.cpp: game: 3 hits, the baseline holds 2"))
        check("--update keeps the lower number", go("--update") == 1 and "b.cpp\tticket\t1\n" in (base / "tools/internal/baseline.tsv").read_text())
        (base / "b.cpp").write_text("x\n")
        check("fewer hits pass with a note", go() == 0 and len(said) == 1 and "--update" in said[0])
        check("--update drops a clean path", go("--update") == 0 and "b.cpp" not in (base / "tools/internal/baseline.tsv").read_text())
        (base / "ok.cpp").write_text("x\n")
        check("an allowed line without a hit fails", go() == 1 and said == ["ok.cpp: allowed line without a hit (keep =)"])
        check("a named clean file passes", go(str(base / "clean.md")) == 0)
        other = pathlib.Path(tmp).resolve() / "other"
        (other / "internal").mkdir(parents=True)
        (other / "internal/c.md").write_text("Zork\n")
        check("another tree has no private path and no baseline", go("--root", str(other)) == 1 and len(said) == 1)
        lists, box = base / "tools/internal", pathlib.Path(tmp).resolve() / "install"
        (lists / "package.txt").write_text("skip: sdk/* | another maker's\nclosed: *.pdb | debug symbols\nrefuse: host | (?i)[a-z]:[\\\\/]+users[\\\\/]+[a-z] | a home folder\nallow: host | Copyright box7 | an author\nallow: game | <!--Zork bindingblock | a word list\ntitle: bin/* | Amber Quarry | a public title\n"
                                           "title: share/jage/docs/api/* | Amber Quarry | a public title\nowed: bin/* | ticket | QQX-12 | QQX-9\n")
        wide = "says Zork to you".encode("utf-16-le")
        def packed(files, method=zipfile.ZIP_DEFLATED):
            data = io.BytesIO()
            with zipfile.ZipFile(data, "w", method) as z:
                for rel, content in files.items():
                    z.writestr(rel, content)
            return data.getvalue()
        def tarred(rel, content):
            data, entry = io.BytesIO(), tarfile.TarInfo(rel)
            entry.size = len(content)
            with tarfile.open(fileobj=data, mode="w") as t:
                t.addfile(entry, io.BytesIO(content))
            return data.getvalue()
        clean = {"sdk/a.txt": b"Zork", "bin/tool": b"\0\1AmberQuarryPass\0 see QQX-12 for it\0", "share/jage/docs/api/c.md": b"AmberQuarry\n",
                 "share/jage/docs/manual/01-a.md": b"# A\n", "LICENSE.txt": b"Copyright box7\n"}
        for rel, data in clean.items():
            (box / rel).parent.mkdir(parents=True, exist_ok=True)
            (box / rel).write_bytes(data)
        check("a package passes with its titles, owed hits, licences and other makers' files", go("--package", str(box)) == 0 and said[-1].endswith("0 with a name of ours; 2 hits of public titles, 1 owed")
              and said[-2].endswith(": qqx-12 (1 hits, QQX-9)"))
        check("a package for users takes no owed hit", go("--package", str(box), "--release") == 1 and said[0] == "bin/tool: ticket: 1 hits: line 2 (QQX-12, owed by QQX-9)")
        (box / "lib").mkdir()
        (box / "lib/n.bin").write_bytes(b"\0quality-amber\0Quarry\0")
        check("two strings side by side are no name", go("--package", str(box)) == 0)
        (box / "lib/n.bin").unlink()
        words, notice = b"\0\1sittingAcademy\n\t\t<!--Zork bindingblock\">imposed\0", b'{"text": "Copyright box7\\nAll rights reserved."}\n'
        for rel, data, beside in (("lib/libplayer.so", words, words + b"\0by Zork Underhill\0"), ("lib/libplayer.so", words, words.replace(b"imposed", b"imposed Zork Underhill")),
                                  ("lib/notices.json", notice, notice.replace(b"reserved.", b"reserved. Built on box7"))):
            (box / rel).write_bytes(data)
            check(f"an allowed text in {rel} passes", go("--package", str(box)) == 0)
            (box / rel).write_bytes(beside)
            check(f"a name beside the allowed text of {rel} fails", go("--package", str(box)) == 1 and said[0].startswith(f"{rel}: ") and ": 1 hits: line " in said[0] and "1 with a name of ours" in said[-1])
            (box / rel).unlink()
        real = ENGINE / LISTS
        if (real / "package.txt").exists():  # the lists of this tree, which the open one does not have
            rules, package = Rules(real), PackageList(real / "package.txt")
            shipped = pathlib.Path(tmp).resolve() / "shipped"
            (shipped / "player/runtime").mkdir(parents=True)
            (shipped / "jage-export.json").write_text("{}")
            for kind, part in package.allow:
                hit = next((m.group(0) for k, pattern in [*rules.patterns(part), *package.refuse] if k == kind for m in pattern.finditer(part)), None)
                check(f"the allowed text {part} holds a hit of its class", hit is not None)
                for rel, form in (("player/runtime/libjage_player.so", "\0\1x {} y{}\0"), ("player/runtime/runtime-notices.json", '{{"text": "x {} y{}"}}\n')):
                    (shipped / rel).write_text(form.format(part, ""), encoding="utf-8")
                    passed = check_package(shipped, real, True, said.append) == 0
                    (shipped / rel).write_text(form.format(part, f" and {hit} Underhill"), encoding="utf-8")
                    said.clear()
                    check(f"{part} passes in {rel} and {hit} beside it fails", passed and check_package(shipped, real, True, said.append) == 1 and said[0].startswith(f"{rel}: {kind}: 1 hits"))
                    (shipped / rel).unlink()
            pack = "nuget/microsoft.netcore.app.runtime.nativeaot.android-arm64.1.0.0.nupkg"
            check("the runtime packs beside a player are another maker's files and nothing else there is", all(any(fnmatch.fnmatchcase(f"player/{at}/{pack}", s) for s in package.skip)
                  for at in ("runtime", "runtimes/android-arm64")) and not any(fnmatch.fnmatchcase(f"player/runtime/{n}", s) for n in ("libjage_player.so", "runtime-notices.json", "nuget/our.kit.1.0.0.nupkg") for s in package.skip))
        for rel, data, want in (("share/jage/docs/manual/01-a.md", b"AmberQuarry\n", "game"),
                                ("lib/c.bin", b"\0\1// the Amber\n// Quarry\0", "game"), ("share/jage/docs/manual/html/01-a.html", b"<p>QQX&#45;12</p>", "ticket"),
                                ("bin/tool", b"\0\1AmberQuarry on BOX7\0", "host"), ("bin/tool", b"\0\1 see QQX-13 now\0", "ticket"), ("lib/a.dll", b"\0\1" + wide + b"\0\1", "game"),
                                ("lib/b.dll", b"\0\1" + "Zork".encode("utf-16-le") + b"\0\1", "game"), ("bin/tool", b"\0\1\0BOX7\0", "host"), ("bin/tool", b"\0C:\\Users\\pat\\a.obj\0", "host"),
                                ("share/jage/templates/a/zork.json", b"{}", "game")):
            before = (box / rel).read_bytes() if (box / rel).exists() else None
            (box / rel).parent.mkdir(parents=True, exist_ok=True)
            (box / rel).write_bytes(data)
            check(f"a package fails on {rel} with {data[:24]}", go("--package", str(box)) == 1 and said[0].startswith(f"{rel}: {want}: 1 hits"))
            (box / rel).unlink() if before is None else (box / rel).write_bytes(before)
        name = b"see box7 there"
        for what, data, want in (("a zip in a zip", packed({"in.zip": packed({"b.txt": name})}), "share/x.bin/in.zip/b.txt: host: 1 hits"), ("a tar.gz", gzip.compress(tarred("c.txt", name)), "share/x.bin/c.txt: host: 1 hits"),
                                 ("a gz", gzip.compress(name), "share/x.bin: host: 1 hits"), ("an xz", lzma.compress(name), "share/x.bin: host: 1 hits"), ("a zstd file", b"\x28\xb5\x2f\xfd" + name, "share/x.bin: an archive this check does not read"),
                                 ("a damaged zip", packed({"b.txt": name})[:40], "share/x.bin: an archive this check does not read")):
            (box / "share/x.bin").write_bytes(data)
            check(f"a package fails on {what}", go("--package", str(box)) == 1 and said[0].startswith(want))
        (box / "share/x.bin").write_bytes(packed({"b.txt": b"a clean text"}))
        check("a clean archive passes", go("--package", str(box)) == 0)
        (box / "share/x.bin").unlink()
        def sent_with(rel, data):
            made = pathlib.Path(tmp).resolve() / "signed.zip"
            made.write_bytes(packed({**{"engine/" + n: c for n, c in clean.items()}, rel: data}))
            return made
        def sealed(path, digest):
            return f"<dict>\n\t<key>{path}</key>\n\t<data>\n\t{digest}\n\t</data>\n</dict>\n".encode()
        seal, sums = "JAGE.app/Contents/_CodeSignature/CodeResources", ("8+Box7/" + "a" * 20 + "=", "8+Box7/" + "a" * 36 + "=")
        for digest in sums:
            check(f"a checksum of {len(digest)} letters in a signed app's list spells no name", go("--package", str(sent_with(seal, sealed("a.md", digest)))) == 0)
        for what, rel, data, line in (("a path beside a checksum", seal, sealed("box7/a.md", sums[0]), 2), ("a text that is no checksum", seal, sealed("a.md", "see box7 there"), 4),
                                      ("a checksum cut short", seal, sealed("a.md", sums[0][:-2] + "="), 4), ("a checksum in another file", "JAGE.app/Contents/list.xml", sealed("a.md", sums[0]), 4)):
            check(f"a package fails on {what} at its line", go("--package", str(sent_with(rel, data))) == 1 and said[0].startswith(f"{rel}: host: 1 hits: line {line} ("))
        for inside in ("engine/", "JAGE.app/Contents/Resources/engine/", "JAGE/engine/"):
            sent = pathlib.Path(tmp).resolve() / "sent.zip"
            sent.write_bytes(packed({inside + rel: data for rel, data in clean.items()}))
            check(f"an engine packed below {inside} is read as its folder", go("--package", str(sent)) == 0 and go("--package", str(sent), "--release") == 1)
        check("the manifest beside the Windows engine is the package's own", [in_engine(n) for n in ("JAGE/jage-export.json", "JAGE/jage-export.sig", "JAGE/note.txt")] == ["jage-export.json", "jage-export.sig", "JAGE/note.txt"])
        (box / "bin/tool.pdb").write_bytes(b"\0box7\0")
        check("debug symbols are named in the night", go("--package", str(box)) == 0 and said[0].startswith("internal_names: bin/tool.pdb is not read"))
        check("a package for users holds none", go("--package", str(box), "--release") == 1 and "bin/tool.pdb: not for a person outside: debug symbols" in said)
        (box / "bin/tool.pdb").unlink()
        (box / "part").mkdir()
        (box / "part/jage-export.json").write_text("{}")
        check("a package of one file is one by its manifest", go("--package", str(box / "part")) == 0)
        check("an empty folder is no package", go("--package", str(box / "sdk")) == 2 and go("--package", str(box / "none")) == 2)
        with open(lists / "private.txt", "a", encoding="utf-8") as f:
            f.write("templates/own | stays private\n")
        home, chapter = "put the path in single quotes, `'C:\\Users\\you\\Games\\Glimmer'`\n", "# A\n\n## Game guide - B\n\n{}\n## Engine reference\n\n{}"
        for rel, text in {"docs/guides/01-a.md": "# A\n" + home, "docs/manual/01-a.md": chapter.format(home, ""), "docs/manual/02-b.md": chapter.format("", home),
                          "docs/manual/03-c.md": home, "templates/a/source/A.cs": home, "templates/own/A.cs": home, "engine/a.cpp": home}.items():
            (base / rel).parent.mkdir(parents=True, exist_ok=True)
            (base / rel).write_text(text, encoding="utf-8")
        want = [f"{rel}: host: 1 hits, which a package refuses: line {n} (C:\\Users\\y)"
                for rel, n in (("docs/guides/01-a.md", 2), ("docs/manual/01-a.md", 5), ("templates/a/source/A.cs", 1))]
        check("a page a package ships fails on what the package refuses, at its line, and no other text does", go("--pages") == 1 and said == want)
        check("a plain run says so too", go() == 1 and [s for s in said if "a package refuses" in s] == want)
        check("a path narrows it", go("--pages", str(base / "docs/guides")) == 1 and said == want[:1] and go("--pages", str(base / "docs/manual/02-b.md")) == 0)
        for rel in ("docs/guides/01-a.md", "docs/manual/01-a.md", "templates/a/source/A.cs"):
            (base / rel).write_text("`'D:\\Games\\Glimmer'`\n", encoding="utf-8")
        check("a path outside the home folder passes", go("--pages") == 0 and said == [])
        (base / "tools/internal/names.txt").unlink()
        check("no list is an error, never a pass", go() == 2)
        for text, why in (("", "no class"), ("# nothing\n", "no class"), ("class: game | titles\n", "a class without a name")):
            (base / "tools/internal/names.txt").write_text(text)
            for argv in ((), ("--package", str(box))):
                try:
                    go(*argv)
                    refused = ""
                except SystemExit as e:
                    refused = str(e)
                check(f"a list with {why} is an error, never a pass", why in refused)
    if all(checks):
        print("internal_names self-test passed")
    return all(checks)


if __name__ == "__main__":
    if "--self-test" in sys.argv[1:]:
        sys.exit(0 if self_test() else 1)
    sys.exit(run(sys.argv[1:]))
