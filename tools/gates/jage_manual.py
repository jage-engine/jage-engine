#!/usr/bin/env python3
"""The public documentation (manual 01, "The public documentation"): the game guides of docs/manual, and docs/guides and docs/api, as far as
jage_manual_release.txt marks a page. A page without a mark, and everything a chapter holds outside its game guide, stays in this repository.
  --out, --check <dir>       the edition of jage.io: the chapters and both model files
  --engine <dir>             what an engine carries below share/jage/docs, written into <dir>; the build runs it for every install
  --check-engine <dir>       that an installed or unpacked share/jage/docs holds these files and no other page
Without an argument both editions are made and checked, with the manual sections that the engine's own texts name."""
import argparse
import html
from pathlib import Path
import posixpath
import re
import subprocess
import sys
from urllib.parse import unquote

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/ci"))
sys.path.insert(0, str(ROOT / "tools/gates"))
import internal_names  # noqa: E402
import provenance  # noqa: E402
from test_temp import temp_dir  # noqa: E402

# Reading order of every chapter in 00-index.md; jage_manual_release.txt marks the public ones.
GROUPS = {
    "Start a game": (39, 1, 14, 11, 10, 26),
    "Write gameplay": (22, 3, 6, 17, 35, 61, 55, 47, 43, 32, 54, 33, 45),
    "Design the interface and sound": (13, 51, 12, 46, 30, 16, 56),
    "Build a world": (34, 36, 60, 41, 42, 48, 37, 38, 18, 40),
    "Draw a frame": (15, 21, 7, 31, 49, 9, 8),
    "Connect players": (25, 27, 29, 53),
    "Test, automate and ship": (2, 4, 5, 20, 44, 28),
}
RELEASE = ROOT / "tools/gates/jage_manual_release.txt"
SECTIONS = ROOT / "tools/gates/jage_manual_sections.txt"
NAMES = ROOT / "tools/internal"
START = "## Game guide - "
END = "## Engine reference"
CONTACT = "info@silentfuture.de"
LINK = re.compile(r"\[([^\]\n]+)\]\(([^)\n]+)\)")
BESIDE = re.compile(r"\[([^\]\n]+)\]\(\.\./(?:guides|api)/[^)\n]+\)")
# what no page for the public holds, beside the names of tools/internal
FORBIDDEN = {
    "address": r"@|://|(?:\d+\.){3}\d+|::[0-9a-f]|\b[0-9a-f]{1,4}:(?:[0-9a-f]{0,4}:){2}",
    "host": r"(?<!\.)forgejo|\.local\b|\.lan\b|localhost",
    "path": r"/(?:volumes|users|home|root|tmp|var|mnt|opt|private)/|[a-z]:[\\/]|\\\\|~/",
    "internal name": "si" + "fu",
}
RULES = {label: re.compile(pattern, re.I) for label, pattern in FORBIDDEN.items()}


def names(folder=NAMES):
    """The names of ours, of internal_names.py. An open tree has no list of them, and none of our workflows either."""
    if (folder / "names.txt").exists():
        return internal_names.Rules(folder)
    if (folder.parents[1] / ".forgejo").exists():
        raise ValueError(f"{folder.parent.name}/{folder.name}/names.txt is missing, so no page was checked for names of ours")
    return None


def leaks(name, text, rules, strict=True, titles=()):
    """The lines of a page that name something of ours; `strict` adds the addresses, hosts and paths a manual chapter never needs."""
    found = []
    for raw in (name, text):
        value = html.unescape(unquote(raw))
        checks = [(kind, pattern) for kind, pattern in rules.patterns(value)] if rules else []
        if strict:
            value = re.sub(r"(?<![\w.+-])" + re.escape(CONTACT) + r"(?![\w.-])", "", value)
            checks += RULES.items()
        for category, rule in checks:
            for hit in rule.finditer(value):
                if internal_names.plain(hit.group(0)) not in titles:
                    found.append(f"{name}:{value.count(chr(10), 0, hit.start()) + 1}: public page contains {category} ({hit.group(0)})")
    return found


def scrub(name, text, rules, **options):
    found = leaks(name, text, rules, **options)
    if found:
        raise ValueError("\n".join(found[:20]))


def check_command(where, line, commands):
    """A command line of a guide names a command, a subcommand and options that the reference's usage holds."""
    command, *rest = line.partition(" -- ")[0].split()[1:] or [""]
    if command not in commands:
        raise ValueError(f"{where}: unknown command {command}")
    if rest and re.fullmatch(r"[a-z][a-z-]*", rest[0]) and rest[0] not in commands[command]:
        raise ValueError(f"{where}: unknown subcommand {rest[0]} of {command}")
    for option in re.findall(r"(?<!\S)--[a-z][a-z0-9-]*", " ".join(rest)):
        if option not in commands[command]:
            raise ValueError(f"{where}: unknown option {option} for {command}")


def guide(name, source, commands):
    lines = source.splitlines()
    markers = []
    fenced = False
    for i, line in enumerate(lines):
        if line.startswith("```"):
            fenced = not fenced
        if not fenced and (line.startswith(START) or line == END):
            markers.append(i)
    if len(markers) != 2 or not lines[markers[0]].startswith(START) or lines[markers[1]] != END:
        raise ValueError(f"{name}: expected one game guide followed by one engine reference")
    first, end = markers
    title = lines[first][len(START):].strip()
    body = lines[first + 1:end]
    if not title or len(title) > 70 or not body or body[0] or body[-1]:
        raise ValueError(f"{name}: give the guide a short title and separate it with blank lines")

    output, prose = [], []
    fence = None
    for number, line in enumerate(body, first + 2):
        where = f"{name}:{number}"
        if line.startswith("```"):
            if fence is not None and line != "```":
                raise ValueError(f"{where}: expected a closing fence")
            fence = line[3:] if fence is None else None
        elif fence is None:
            if line.startswith("#"):
                if not line.startswith("### "):
                    raise ValueError(f"{where}: use ### for a task inside a game guide")
                line = line[1:]
            for span in re.findall(r"`(jage [^`]+)`", line):
                check_command(where, span, commands)
            prose.append(line)
        elif fence == "sh" and line.strip().startswith("jage "):
            check_command(where, line, commands)
        output.append(line)
    if fence is not None:
        raise ValueError(f"{name}: unclosed code example")
    text = "\n".join(prose).strip()
    blocks = re.split(r"\n{2,}", text)
    if not blocks[0] or blocks[0].startswith(("#", "|", ">", "1.")) or len(blocks[0].split()) > 55:
        raise ValueError(f"{name}: start with a short overview")
    if text.count("\n## ") < 2 or "\n1. " not in text or "\n|---" not in text or "```" not in output:
        raise ValueError(f"{name}: expected task headings, steps, a table and a fenced example")
    long = next((block for block in blocks if not block.startswith(("|", "1. ")) and len(block.split()) > 75), None)
    if long:
        raise ValueError(f"{name}: split a paragraph of {len(long.split())} words, at most 75: {' '.join(long.split()[:8])}")
    return title, blocks[0], "\n".join(output).strip()


def field_reference(api, guides):
    """Include structured schema columns only, never the registry's free-form notes."""
    mentioned = set(re.findall(r"`([A-Z]\w*)`", guides))
    parts = []
    active = False
    for line in (api / "components.md").read_text(encoding="utf-8").splitlines():
        if line == "## Structs":
            break
        if line.startswith("## "):
            active = line[3:] in mentioned
            if active:
                parts.append(f"\n{line}\n\n| Field | Type | Default | Constraints | Flags |\n|---|---|---|---|---|")
        elif active and line.startswith("| ") and not line.startswith("| Field |"):
            fields = line.split("|", 6)
            if len(fields) != 7:
                raise ValueError("unexpected component table in docs/api")
            parts.append("|".join(fields[:6]) + "|")
    if not parts:
        raise ValueError("no component fields found for the game guides")
    return "# Component field reference\n" + "\n".join(parts) + "\n"


def platform_options():
    """The options `jage build` takes for one platform alone, as its exporters declare them."""
    sources = (ROOT / "engine/build/src/exporters").rglob("*.cpp")
    tables = "".join(re.findall(r"ExporterOption kOptions\[\] = \{.*?\};", "".join(p.read_text(encoding="utf-8") for p in sorted(sources)), re.S))
    return {"--" + name for name in re.findall(r'\{"([a-z][a-z0-9-]*)"', tables)}


def command_options(api):
    """Per command every option and every plain word of its usage."""
    commands = {}
    for row in (api / "cli.md").read_text(encoding="utf-8").splitlines():
        match = re.match(r"\| `([\w-]+)` \|", row)
        if match:
            usage = row.split(" | ")[-1]
            commands[match[1]] = set(re.findall(r"(?<![\w-])(?:--)?[a-z][a-z0-9-]*", usage)) | (platform_options() if "the platform's options" in usage else set())
    return commands


def marked(path=RELEASE):
    """The marked pages by folder: {"manual": [...], "guides": [...], "api": [...]}."""
    pages = {"manual": [], "guides": [], "api": []}
    for line in path.read_text(encoding="utf-8").splitlines():
        folder, slash, name = line.strip().partition("/")
        if not line.strip() or line.startswith("#"):
            continue
        if folder not in pages or not slash or "/" in name or name in pages[folder]:
            raise ValueError(f"{path.name}: one line per page, manual/<file>, guides/<file> or api/<file>: {line.strip()}")
        pages[folder].append(name)
    return pages


def release_list(path=RELEASE):
    return marked(path)["manual"]


def slugs(text):
    """The anchors of a page's headings, as jage manual html makes them (engine/core/src/markdown.cpp, slug_of)."""
    seen, found, fenced = {}, set(), False
    for line in text.splitlines():
        if line.startswith("```"):
            fenced = not fenced
        heading = None if fenced else re.match(r"#{1,6} (.*)", line)
        if heading:
            plain = re.sub(r"[`*]", "", LINK.sub(r"\1", heading[1])).strip()
            base = "".join(c.lower() if c.isascii() and c.isalnum() else "-" if c in " -" else c if c == "_" or ord(c) > 127 else "" for c in plain)
            slug = base
            while slug in found:
                seen[base] = seen.get(base, 0) + 1
                slug = f"{base}-{seen[base]}"
            found.add(slug)
    return found


def broken_links(files, more=()):
    """Links that reach no page of `files` or no heading of the page; `more` names pages another step adds."""
    pages = {name: data.decode("utf-8") for name, data in files.items() if name.endswith(".md")}
    anchors = {name: slugs(text) for name, text in pages.items()}
    found = []
    for name, text in pages.items():
        for number, line in enumerate(re.sub(r"(?ms)^```.*?^```$", lambda m: "\n" * m[0].count("\n"), text).split("\n"), 1):
            for _, target in LINK.findall(re.sub(r"`[^`]*`", "", line)):
                if re.match(r"https?://|mailto:", target):
                    continue
                file, _, anchor = target.partition("#")
                page = posixpath.normpath(posixpath.join(posixpath.dirname(name), file)) if file else name
                if page not in pages and page not in more:
                    found.append(f"{name}:{number}: a link to {target}, which is no public page")
                elif anchor and page in anchors and anchor not in anchors[page]:
                    found.append(f"{name}:{number}: a link to {target}, a section the public page does not hold")
    return found


def edition(docs, release=None, alone=True):
    """The manual of jage.io, which has no guide or API page: links to those become text. An engine keeps them (`alone` false)."""
    manual, api = docs / "manual", docs / "api"
    expected = [n for group in GROUPS.values() for n in group]
    index = (manual / "00-index.md").read_text(encoding="utf-8")
    chapter_files = re.findall(r"\((\d\d-[a-z0-9-]+\.md)\)", index)
    if sorted(expected) != sorted(int(name[:2]) for name in chapter_files) or len(set(expected)) != len(expected):
        raise ValueError("reading groups differ from the chapters of the manual index")
    rules = names()
    release = release_list() if release is None else list(release)
    if not release or len(set(release)) != len(release):
        raise ValueError(f"{RELEASE.name}: name each public chapter once")
    for name in release:
        if name not in chapter_files:
            raise ValueError(f"{RELEASE.name}: {name} is not a chapter of 00-index.md")
    public_numbers = {int(name[:2]) for name in release}
    commands = command_options(api)
    chapters = {}
    for name in chapter_files:
        number = int(name[:2])
        source = (manual / name).read_text(encoding="utf-8")
        title, summary, body = guide(name, source, commands)
        public = name
        chapters[number] = (public, title, summary, body)

    home = ["# JAGE Engine manual"]
    if 39 in public_numbers:
        home.append("Start with [Your first game](39-first-game.md) to create, test and package a small 3D game.")
    llms = ["# JAGE Engine manual", "> Game development with JAGE. [Full manual and component fields](llms-full.txt)",
            "## Manual\n\n- [Contents](manual/00-index.md)"]
    pages = {}
    for group, numbers in GROUPS.items():
        numbers = [number for number in numbers if number in public_numbers]
        if not numbers:
            continue
        links, entries = [], []
        for number in numbers:
            name, title, summary, body = chapters[number]
            body = BESIDE.sub(r"\1", body) if alone else body
            links.append(f"- [{title}]({name})")
            entries.append(f"- [{title}](manual/{name}) - {summary}")
            pages[name] = f"# {number:02} - {title}\n\n{body}\n\n[All chapters](00-index.md)\n"
        home.append(f"## {group}\n\n" + "\n".join(links))
        llms.append(f"## {group}\n\n" + "\n".join(entries))
    home.append(f"Questions about JAGE? Contact {CONTACT}")
    pages = {"00-index.md": "\n\n".join(home) + "\n", **pages}
    full = ["# JAGE Engine manual"]
    files = {}
    for name, page in pages.items():
        files["manual/" + name] = page
        heading, body = page.split("\n\n", 1)
        body = LINK.sub(r"[\1](manual/\2)", body)
        full.append(f"{heading}\n\nPath: `manual/{name}`\n\n{body.rstrip()}")
    broken = broken_links({name: page.encode("utf-8") for name, page in files.items()})
    if broken and alone:
        raise ValueError("\n".join(broken))
    full.append(field_reference(api, "\n".join(pages.values())).rstrip())
    files["llms.txt"] = "\n\n".join(llms) + "\n"
    files["llms-full.txt"] = "\n\n---\n\n".join(full) + "\n"
    for name, text in files.items():
        scrub(name, text, rules)
    return {name: data.encode("utf-8") for name, data in files.items()}


def api_page(name, text):
    """A generated page without what only this repository's own work needs: the gate that keeps it current, tests and measurements."""
    text = re.sub(r" `tools/gates/[^`]+` fails CI when this file is stale\.", "", text)
    if name != "quality.md":
        return text
    lines, drop = [], None
    for line in text.split("\n"):
        cells = re.split(r"(?<!\\)\|", line)
        if line.startswith("| key |"):
            drop = {i for i, cell in enumerate(cells) if cell.strip() in ("evidence", "measured")}
        lines.append("|".join(c for i, c in enumerate(cells) if i not in drop) if drop and line.startswith("|") else line)
    return "\n".join(lines)


def engine_edition(docs, release=None, rules=None):
    """The pages an engine carries below share/jage/docs; jage manual html makes the portal and its model files from them."""
    marks = marked() if release is None else release
    rules = rules or names()
    titles = internal_names.titles(NAMES) if rules else set()
    files = {name: data for name, data in edition(docs, marks["manual"], alone=False).items() if name.startswith("manual/")}
    found = []
    for folder in ("guides", "api"):
        for name in marks[folder]:
            source = docs / folder / name
            if not source.is_file():
                raise ValueError(f"{RELEASE.name}: docs/{folder}/{name} does not exist")
            text = source.read_text(encoding="utf-8")
            if folder == "api":
                text = api_page(name, text)
            found += leaks(f"{folder}/{name}", text, rules, strict=False, titles=titles if folder == "api" else ())
            files[f"{folder}/{name}"] = text.encode("utf-8")
    found += broken_links(files, more=("api/csharp.md",))
    if found:
        raise ValueError("\n".join(found[:40]))
    return files


NAMED = re.compile(r'\b(?:(?:[Mm]anual|[Cc]hapters?) |(?<!/)(?=\d\d-[a-z0-9-]+\.md))(\d\d)(?:-[a-z0-9-]+\.md`?)?(?:,? \(?\\?"([^"\\]{2,80})\\?")?')
SHIPPED = ("engine/shaders/library", "engine/editor/shaders", "engine/editor/theme", "tools/blender/jage_bridge")
EVIDENCE = re.compile(r'\.(?:evidence|cost_note)\s*=\s*(?:"(?:[^"\\]|\\.)*"\s*)+')
LITERAL = re.compile(r'(?<!\\)"((?:[^"\\\n]|\\.)*)"')


def without_sources(text):
    """A shader without its source lines (manual 01, "Provenance"): they name the reason in this repository's manual, for whoever changes the engine."""
    lines = text.split("\n")
    for number, _, own in provenance.lines_of(text):
        if own:
            lines[number - 1] = lines[number - 1].split("//", 1)[0]
    return "\n".join(lines)


def shipped_texts(root, files):
    """(path, text) of what a user reads outside the manual: strings of the binary, documentation comments, templates and the other pages."""
    for name, data in files.items():
        if not name.startswith("manual/"):
            yield name, data.decode("utf-8")
    for folder in SHIPPED:  # these go to the user as they are, comments included
        for path in sorted((root / folder).rglob("*")):
            if path.is_file() and path.suffix in (".slang", ".hlsl", ".uss", ".py", ".json"):
                text = path.read_text(encoding="utf-8")
                yield path.relative_to(root).as_posix(), without_sources(text) if path.suffix == ".slang" else text
    rules = names()
    private = rules.private if rules else ()
    for folder in ("engine", "cli", "csharp", "templates"):
        for path in sorted((root / folder).rglob("*")):
            rel = path.relative_to(root).as_posix()
            if re.search(r"/(?:tests|bin|obj)/", rel) or rel.startswith("engine/test/") or not path.is_file() or internal_names.gate_args.kept(rel, private):
                continue
            if folder == "templates" or rel.startswith("engine/framework/starter/"):
                if path.suffix in (".md", ".json", ".cs", ".yml", ".uss", ".xml", ".sh", ".py", ".txt"):
                    yield rel, path.read_text(encoding="utf-8")
            elif path.suffix in (".cpp", ".hpp", ".mm", ".cs"):
                # the tests and measurements behind a render key are printed by `jage docs` alone
                lines = EVIDENCE.sub("", path.read_text(encoding="utf-8")).split("\n")
                kept = []
                for line in lines:
                    bare = line.strip()
                    if bare.startswith("///"):
                        kept.append(bare if path.suffix == ".cs" else "")
                    else:
                        kept.append("" if bare.startswith("//") else "\n".join(m[1] for m in LITERAL.finditer(line)))
                yield rel, "\n".join(kept)


def unknown_sections(root, files, listed):
    """(findings, {"NN Section": first path that names it}): the chapters and sections a shipped text names and no public page holds; a listed one is no finding."""
    headings = {}
    for name, data in files.items():
        if re.match(r"manual/\d\d-", name):
            headings[name[7:9]] = {re.sub(r"[`*]", "", h).strip().lower() for h in re.findall(r"(?m)^#{2,6} (.*)$", data.decode("utf-8"))}
    found, missing = [], {}
    for path, text in shipped_texts(root, files):
        for chapter, section in NAMED.findall(text):
            if chapter not in headings:
                found.append(f"{path}: names manual {chapter}, which is not public")
            elif section and section.strip().lower() not in headings[chapter]:
                missing.setdefault(f"{chapter} {section.strip()}", path)
    found += [f"{path}: names manual {key[:2]}, \"{key[3:]}\", a section no user can read: write it into the chapter's game guide or name the chapter alone"
              for key, path in sorted(missing.items()) if key not in listed]
    return found, missing


def verify(directory, files):
    if directory.is_symlink() or not directory.is_dir():
        raise ValueError(f"{directory}: expected a directory")
    actual = set()
    for path in directory.rglob("*"):
        name = path.relative_to(directory).as_posix()
        if path.is_symlink() or (name != "manual" and not path.is_file()):
            raise ValueError(f"{name}: unexpected entry in public output")
        if path.is_file():
            actual.add(name)
            if name not in files or path.read_bytes() != files[name]:
                raise ValueError(f"{name}: unexpected or stale public output")
    if actual != files.keys():
        raise ValueError(f"missing public files: {sorted(files.keys() - actual)}")


def sync(files, directory):
    """Makes `directory` hold these files and no other: the build owns the folder."""
    directory.mkdir(parents=True, exist_ok=True)
    for path in sorted(directory.rglob("*"), reverse=True):
        rel = path.relative_to(directory).as_posix()
        if rel == "manual/html" or rel.startswith("manual/html/"):
            continue
        if path.is_file() and rel not in files:
            path.unlink()
    for name, data in files.items():
        path = directory / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if not path.is_file() or path.read_bytes() != data:
            path.write_bytes(data)


def check_engine(files, directory):
    """What an installed share/jage/docs holds differently: a page that is not public, a public page that is missing or has other text."""
    portal = "manual/html/"
    found = []
    here = {p.relative_to(directory).as_posix() for p in directory.rglob("*") if p.is_file()}
    allowed = {"llms.txt", "llms-full.txt", "VERSION.md", "api/csharp.md"}
    if any(name.startswith(portal) for name in here):
        # the portal links the Markdown beside it and holds no copy
        allowed |= {portal + name for name in ("chapters.json", "learn-index.json", "manual.css", "site.js", "search-index.js", "index.html", "reference.html", "api-csharp.html")}
        for name in files:
            folder, page = name.split("/")
            if page.endswith(".md"):
                stem = page[:-3]
                if page != "00-index.md":
                    allowed.add(portal + {"manual": stem, "guides": "guide-" + stem, "api": "api-" + stem}[folder] + ".html")
    for name in sorted(files):
        path = directory / name
        if not path.is_file():
            found.append(f"{name}: a public page the engine does not carry")
        elif path.read_bytes() != files[name]:
            found.append(f"{name}: not the public text")
    found += [f"{name}: no public page" for name in sorted(here - set(files) - allowed)]
    return found


def publish(files, directory):
    directory.mkdir(parents=True, exist_ok=True)
    if directory.is_symlink() or any(directory.iterdir()):
        raise ValueError(f"{directory}: use a new or empty output directory")
    (directory / "manual").mkdir()
    for name, data in files.items():
        (directory / name).write_bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--out", type=Path, help="write the site's edition to a new or empty directory")
    mode.add_argument("--check", type=Path, help="verify an existing edition of the site byte for byte")
    mode.add_argument("--engine", type=Path, help="write the pages of an engine, for the build")
    mode.add_argument("--check-engine", type=Path, help="verify the share/jage/docs of an engine")
    mode.add_argument("--list-sections", action="store_true", help="print the sections the engine names and no public chapter holds")
    parser.add_argument("--site", type=Path, help="also run the jage.io checkout's public gate")
    args = parser.parse_args()
    if args.engine or args.check_engine or args.list_sections:
        pages = engine_edition(ROOT / "docs")
        if args.list_sections:
            print("\n".join(sorted(unknown_sections(ROOT, pages, set())[1])))
        elif args.engine:
            sync(pages, args.engine)
        else:
            found = check_engine(pages, args.check_engine)
            if found:
                raise ValueError("\n".join(found[:40]))
            print(f"public manual: {args.check_engine} holds the {len(pages)} public pages and no other")
        return
    files = edition(ROOT / "docs")
    with temp_dir("public-manual") as tmp:
        stage = Path(tmp)
        publish(files, stage)
        subprocess.run([sys.executable, "-X", "utf8", str(ROOT / "tools/gates/console_terms.py"), "--root", str(stage)], check=True)
        if args.site:
            subprocess.run(["node", str(args.site / "scripts/public-gate.mjs"), str(stage)], check=True)
        if args.check:
            verify(args.check, files)
        if args.out:
            publish(files, args.out)
    if not args.out and not args.check:
        pages = engine_edition(ROOT / "docs")
        listed = {line for line in SECTIONS.read_text(encoding="utf-8").splitlines() if line and not line.startswith("#")} if SECTIONS.exists() else set()
        found, missing = unknown_sections(ROOT, pages, listed)
        if found:
            raise ValueError("\n".join(found[:40]))
        done = sorted(listed - set(missing))
        if done:
            print(f"public manual: {len(done)} lines of {SECTIONS.name} are done, remove them: {', '.join(done[:5])}")
        print(f"public manual: an engine carries {len(pages)} pages; {len(missing)} sections its texts name are not public")
    print(f"public manual: {len(files) - 3} chapters, index and both model files checked")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"public manual: {error}")
