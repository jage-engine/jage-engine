#!/usr/bin/env python3
"""Editor command parameter gate (manual 14, "Parameters a command does not declare"): a handler reads no parameter its command does not declare.

Usage: command_params.py [--root <tree>]. Session::run refuses a name the command does not declare, so a read of one is dead: the parameter
is missing in the CommandParam array or the read is a leftover. The gate follows each JAGE_EDITOR_COMMAND's handler through the functions
that take its CommandArgs (str, num, flag, get, whole, params.find), with keys given as literals, through loops over literal lists and as
arguments. SHARED names the keys a helper of several commands reads and a command does not take, FAMILIES the commands whose handlers
share one body: there a key any command of the family declares counts. An entry of SHARED no read needs any more is a finding too.
Exit 1 and one line per finding; --self-test runs the gate on sources of its own."""
import collections
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import gate_args  # noqa: E402

READS = "str|num|flag|get|whole"
FAMILIES = ("anim.graph.", "keys.", "paint.", "sequence.", "terrain.", "vfxgraph.")
SHARED = {
    "impostor.bake": {"write"},  # one body runs the three modes
    "impostor.capture": {"out"},
    "impostor.inspect": {"write"},
    "nav.raycast": {"max_nodes"},  # one reader fills every query
    "nav.sample": {"max_nodes"},
    "panel.read": {"pitch", "preview", "yaw"},  # one body with panel.orbit, which turns the preview
    "region.add": {"id"},  # one writer adds and sets
    "region.set": {"entity", "name", "stable"},
    "roads.open": {"create", "edit"},  # one body reads a network and writes an edit of it
    "spline.corridor.apply": {"bowl", "drop", "lean"},  # one table holds each list's name beside its one value's
    "spline.corridor.point": {"bank_blends", "bank_layers", "bed_blends", "bed_layers", "bowls", "depths", "drops", "leans", "shoulder_blends", "shoulder_layers",
                              "shoulders", "side_slopes", "widths"},
    "spline.point.roll": {"width"},  # one handler sets both
    "spline.point.width": {"roll"},
    "transform.align": {"id"},  # the reader of one or more entities
    "transform.distribute": {"id"},
    "transform.drop": {"pivot", "space"},  # one frame reader for every transform command
    "transform.move": {"pivot"},
    "transform.snap": {"pivot", "space"},
    "viewport.clipmap": {"height", "width"},  # one body with viewport.gi, which sizes the view
}
# declared by code the gate does not run: region.set's array is region.add's with an id in front and without entity and stable
COMPUTED = {"kRegionSet": ("kRegionAdd", {"name", "entity", "stable"}, {"id"})}


def blank_comments(text):
    """The source with comments and raw strings blanked, line numbers kept."""
    out, i = [], 0
    while i < len(text):
        if text.startswith("//", i):
            end = text.find("\n", i)
            end = len(text) if end < 0 else end
            out.append(" " * (end - i))
        elif text.startswith("/*", i):
            end = text.find("*/", i)
            end = len(text) if end < 0 else end + 2
            out.append(re.sub(r"[^\n]", " ", text[i:end]))
        elif text.startswith('R"', i) and (i == 0 or not text[i - 1].isalnum()):
            close = ")" + re.match(r'R"([^(]*)\(', text[i:]).group(1) + '"'
            end = text.find(close, i) + len(close)
            out.append('"' + re.sub(r"[^\n]", "_", text[i + 1:end - 1]) + '"')
        elif text[i] == '"':
            end = string_end(text, i) + 1
            out.append(text[i:end])
        elif text[i] == "'" and not (i and text[i - 1].isalnum()):
            end = i + 1
            while text[end] != "'":
                end += 2 if text[end] == "\\" else 1
            end += 1
            out.append("' '" + " " * (end - i - 3))
        else:
            end = i + 1
            out.append(text[i])
        i = end
    return "".join(out)


def string_end(text, i):
    i += 1
    while text[i] != '"':
        i += 2 if text[i] == "\\" else 1
    return i


def closing(text, i):
    """The index of the bracket that closes the one at i."""
    pair, depth = {"(": ")", "{": "}", "[": "]"}[text[i]], 0
    opened = text[i]
    while i < len(text):
        if text[i] == '"':
            i = string_end(text, i)
        elif text[i] == opened:
            depth += 1
        elif text[i] == pair:
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return len(text)


def enclosing(text, i, stops=";{}"):
    """The bracket that opens around i, -1 when a statement starts first."""
    depth = 0
    while i >= 0:
        if text[i] in ")]":
            depth += 1
        elif text[i] in "([":
            if depth == 0:
                return i
            depth -= 1
        elif text[i] in stops and depth == 0:
            return -1
        i -= 1
    return -1


def split(text):
    """The parts of an argument list, split at its outer commas."""
    parts, depth, start, i = [], 0, 0, 0
    while i < len(text):
        if text[i] == '"':
            i = string_end(text, i)
        elif text[i] in "([{":
            depth += 1
        elif text[i] in ")]}":
            depth -= 1
        elif text[i] == "," and depth == 0:
            parts.append(text[start:i].strip())
            start = i + 1
        i += 1
    last = text[start:].strip()
    return parts + [last] if last else parts


def strings(text):
    return set(re.findall(r'"([^"]*)"', text))


def param_name(text):
    m = re.search(r"(\w+)$", re.sub(r"=.*$", "", text, flags=re.S).strip())
    return m.group(1) if m else ""


class Sources:
    def __init__(self, texts):
        self.files, self.arrays, self.functions, self.commands, self.odd = {}, collections.defaultdict(dict), collections.defaultdict(list), [], []
        for path, raw in texts.items():
            if re.search(r"CommandArgs|CommandParam|JAGE_EDITOR_COMMAND\(", raw):
                self.files[path] = self.expand(blank_comments(raw))
        for path, text in self.files.items():
            self.read_arrays(path, text)
            self.read_functions(path, text)
            self.read_commands(path, text)

    @staticmethod
    def expand(text):
        """Object-like macros that hold parameter rows, put in where they are used."""
        for m in re.finditer(r"^#define (\w+)[ \t]+((?:[^\n]*\\\n)*[^\n]*)", text, re.M):
            body = m.group(2).replace("\\\n", "\n")
            if '{"' in body and "#" not in body:
                text = text[:m.end()] + re.sub(r"\b" + m.group(1) + r"\b", lambda _, b=body: b.strip(), text[m.end():])
        return text

    def read_arrays(self, path, text):
        for m in re.finditer(r"\bCommandParam\s+(\w+)\s*\[\s*\w*\s*\]\s*=?\s*\{", text):
            rows = split(text[m.end():closing(text, m.end() - 1)])
            self.arrays[path][m.group(1)] = [split(r[1:-1])[0].strip('"') if r.startswith("{") else "@" + r for r in rows]
        for m in re.finditer(r"\bCommandParam\s+(\w+)\s*=?\s*\{", text):
            row = split(text[m.end():closing(text, m.end() - 1)])
            self.arrays[path][m.group(1)] = [row[0].strip('"')] if row else []
        for m in re.finditer(r"\bspan<const CommandParam>\s+(\w+)\s*\{\s*\}", text):
            self.arrays[path][m.group(1)] = []

    def read_functions(self, path, text):
        for m in re.finditer(r"\bCommandArgs\s*&?\s*(\w*)", text):
            i = enclosing(text, m.start() - 1)
            if i < 0:
                continue
            end = closing(text, i)
            after = re.match(r"\s*(const\b)?\s*(noexcept)?\s*(->\s*[\w:<>]+)?\s*\{", text[end + 1:end + 80])
            if not after:
                continue
            named = re.search(r"([\w~]+)\s*$", text[:i]) or re.search(r"(\w+)\s*=\s*\[[^\]]*\]\s*$", text[:i])
            body = end + after.end()
            self.functions[named.group(1) if named else ""].append(
                {"file": path, "params": split(text[i + 1:end]), "args": m.group(1), "body": text[body:closing(text, body) + 1], "at": i})

    def read_commands(self, path, text):
        def add(name, params, handler, at):
            self.commands.append({"name": name, "params": params, "handler": handler, "file": path, "line": text.count("\n", 0, at) + 1})

        for m in re.finditer(r'#define (\w+)\(op,([^)]*)\)\s*\\\s*JAGE_EDITOR_COMMAND\("([\w.]+)" op,((?:[^\n]*\\\n)*[^\n]*)', text):
            fields = 1 + [x.strip() for x in m.group(2).split(",")].index("fields")
            handler = re.search(r"return (\w+)\(", m.group(4)).group(1)
            for use in re.finditer(r"^" + m.group(1) + r"\(", text, re.M):
                row = split(text[use.end():closing(text, use.end() - 1)])
                add(m.group(3) + row[0].strip('"'), row[fields], handler, use.start())
        for m in re.finditer(r"\bJAGE_EDITOR_COMMAND\(", text):
            row = split(text[m.end():closing(text, m.end() - 1)])
            if len(row) > 6 and re.fullmatch(r'"[^"]*"', row[0]):
                add(row[0].strip('"'), row[5], row[6], m.start())
            elif not re.search(r"#define[^\n]*(\\\n[^\n]*)*$", text[:m.start()]):
                self.odd.append(f"{path}:{text.count(chr(10), 0, m.start()) + 1}: a command the gate cannot read: {row[:1]}")

    def named(self, name, path):
        found = self.functions.get(name, [])
        return [f for f in found if f["file"] == path] or found

    def declared(self, path, name):
        """The names of a CommandParam array, None when the gate cannot read it."""
        if re.fullmatch(r"(std::span<.*>)?\s*\{\}", name.strip()):
            return set()
        name = name.split("::")[-1].strip()
        if name in COMPUTED:
            base, without, more = COMPUTED[name]
            rows = self.declared(path, base)
            return None if rows is None else (rows - without) | more
        home = path if name in self.arrays[path] else next((p for p in list(self.arrays) if name in self.arrays[p]), None)
        if home is None:
            return None
        out = set()
        for row in self.arrays[home][name]:
            ref = re.fullmatch(r"@([\w:]+)(?:\[(\d+)\])?", row)
            if ref:
                row = self.arrays[home].get(ref.group(1).split("::")[-1], [""] * 99)[int(ref.group(2) or 0)]
            if row and not row.startswith("@"):
                out.add(row)
        return out

    def reads(self, function, bound, seen):
        """The keys a function reads from its CommandArgs; `bound` holds the literals its parameters may be."""
        mark = (function["file"], function["at"], tuple(sorted((k, tuple(sorted(v))) for k, v in bound.items())))
        if mark in seen or not function["args"]:
            return set()
        seen.add(mark)
        body, args, whole = function["body"], function["args"], self.files[function["file"]]
        local, spans = dict(bound), []

        def listed(name):
            """The literals of a list or of a parameter named so."""
            name = name.strip().split("::")[-1]
            if name in bound:
                return bound[name]
            if re.fullmatch(r"\w+", name):
                for text in (body, whole):
                    m = re.search(r"\b" + name + r"\s*(?:\[\s*\w*\s*\])?\s*=?\s*\{", text)
                    if m:
                        return strings(text[m.end():closing(text, m.end() - 1)])
            return set()

        def statement_end(i):
            while body[i] in " \n":
                i += 1
            if body[i] == "{":
                return closing(body, i)
            depth = 0
            while i < len(body):
                if body[i] == '"':
                    i = string_end(body, i)
                elif body[i] in "({[":
                    depth += 1
                elif body[i] in ")}]":
                    depth -= 1
                    if depth == 0 and body[i] == "}" and not re.match(r"\s*(else|[),;])", body[i + 1:i + 12]):
                        return i
                elif body[i] == ";" and depth == 0:
                    return i
                i += 1
            return i

        for m in re.finditer(r"for\s*\(", body):
            end = closing(body, m.end() - 1)
            head = re.match(r"\s*(?:constexpr\s+)?(?:const\s+)?[\w:]+\s*[&*]?\s*(?:const\s+)?(\w+|\[[^\]]*\])\s*:(?!:)\s*(.*)$", body[m.end():end], re.S)
            if head:
                over = head.group(2)
                if head.group(1).startswith("[") and over.startswith("{"):
                    keys = {s.group(1) for s in (re.search(r'"([^"]*)"', row) for row in split(over[1:-1])) if s}
                else:
                    keys = strings(over) or listed(over)
                spans.append((end, statement_end(end + 1), head.group(1).strip("[]").split(",")[0].strip(), keys))
        for m in re.finditer(r"\b(\w+)\s*=\s*\[[^\]]*\]\s*\(", body):  # a lambda called with literals
            end = closing(body, m.end() - 1)
            names, start = [param_name(x) for x in split(body[m.end():end])], body.find("{", end)
            stop = closing(body, start)
            for call in re.finditer(r"(?<![\w.])" + m.group(1) + r"\s*\(", body):
                if not m.start() <= call.start() <= start:
                    for name, value in zip(names, split(body[call.end():closing(body, call.end() - 1)])):
                        if strings(value):
                            spans.append((start, stop, name, strings(value)))
        for m in re.finditer(r"(?:const\s+)?(?:auto|char|std::string_view|std::string)\s*\*?\s*(?:const\s+)?(\w+)\s*=\s*([^;]*?);", body):
            if strings(m.group(2)) and args + "." not in m.group(2):
                local[m.group(1)] = local.get(m.group(1), set()) | strings(m.group(2))

        def keys_of(text, at):
            word = re.match(r"\s*(\w+)", text)
            if strings(text) or not word:
                return strings(text)
            word = word.group(1)
            inside = set().union(*[keys for start, stop, name, keys in spans if name == word and start <= at <= stop])
            return inside or local.get(word) or listed(word)

        out = set()
        for m in re.finditer(r"\b" + args + r"\s*\.\s*(?:(?:" + READS + r")|params\s*\.\s*find)\s*\(", body):
            given = split(body[m.end():closing(body, m.end() - 1)])
            if given:
                out |= keys_of(given[0], m.start())
        quiet = re.sub(r'"(?:\\.|[^"\\])*"', lambda s: '"' + "_" * (len(s.group(0)) - 2) + '"', body)
        for m in re.finditer(r"(?<![\w.])" + args + r"(?![\w.(\[])", quiet):  # handed on to another function
            i = enclosing(quiet, m.start() - 1)
            called = re.search(r"(\w+)\s*(?:<[^<>;]*>)?\s*$", body[:i]) if i >= 0 and body[i] == "(" else None
            if not called:
                continue
            values = split(body[i + 1:closing(body, i)])
            for target in self.named(called.group(1), function["file"]):
                given = {}
                for k, parameter in enumerate(target["params"]):
                    text = values[k] if k < len(values) else (re.search(r"=\s*(.*)$", parameter, re.S) or [None, ""])[1]
                    keys = strings(text) or (keys_of(text, m.start()) if re.fullmatch(r"\w+", text) else set())
                    if keys:
                        given[param_name(parameter)] = keys
                out |= self.reads(target, given, seen)
        return out


def findings(texts, shared=None):
    shared = SHARED if shared is None else shared
    sources = Sources(texts)
    out, rows, family = list(sources.odd), [], collections.defaultdict(set)
    for c in sources.commands:
        where = f"{c['file']}:{c['line']}: {c['name']}"
        declared = sources.declared(c["file"], c["params"])
        if declared is None:
            out.append(f"{where}: the gate cannot read its parameters {c['params'][:60]}")
            continue
        handler = c["handler"].lstrip("+& ").strip()
        if handler.startswith("["):
            at = sources.files[c["file"]].find(handler[:40])
            bodies = [f for group in sources.functions.values() for f in group if f["file"] == c["file"] and at <= f["at"] <= at + 80]
        else:
            bodies = sources.named(re.sub(r"<.*>$", "", handler).split("::")[-1], c["file"])
        if not bodies:
            out.append(f"{where}: the gate finds no handler {handler[:60]}")
        read = set().union(*[sources.reads(f, {}, set()) for f in bodies])
        rows.append((c["name"], where, declared, read))
        for prefix in FAMILIES:
            if c["name"].startswith(prefix):
                family[prefix] |= declared
    for name, where, declared, read in rows:
        known = declared | set().union(*[family[p] for p in FAMILIES if name.startswith(p)])
        spare = shared.get(name, set())
        for key in sorted(read - known - spare):
            out.append(f"{where} reads {key} and does not declare it: a call that passes it is refused")
        for key in sorted(spare - (read - known)):
            out.append(f"{where}: SHARED names {key}, which it does not read or declares by now")
    for name in sorted(set(shared) - {r[0] for r in rows}):
        out.append(f"SHARED names {name}, which is no command")
    return out, len(rows)


def self_test():
    source = """
constexpr CommandParam kNone[] = {{"", "", "", false}};
constexpr CommandParam kOne[] = {{"out", "string", "a, b", false}, {"size", "array", "", false}};
constexpr CommandParam kTwo[] = {kOne[1], {"id", "string", "", true}};
bool both(const CommandArgs& a, const char* key, const char* more = "size") { return a.get(key) != nullptr && a.get(more); }
CommandResult fine(Session& s, const CommandArgs& a) { for (const char* k : {"out", "size"}) (void)a.num(k); return ok(a.str("out")); }  // a.str("comment")
CommandResult loose(Session& s, const CommandArgs& a) { const auto part = [&](const char* k) { return a.get(k); }; part("deep"); return both(a, "path"); }
CommandResult two(Session&, const CommandArgs& a) { (void)a.params.find("id"); return done(R"(a.str("raw"))"); }
JAGE_EDITOR_COMMAND("x.fine", "Fine", "X", "", "reads (what) it declares", kOne, &fine, false, false, false);
JAGE_EDITOR_COMMAND("x.loose", "Loose", "X", "", "reads two more", kOne, &loose, false, false, false);
JAGE_EDITOR_COMMAND("x.two", "Two", "X", "", "", kTwo, &two, false, false, false);
JAGE_EDITOR_COMMAND("x.lambda", "Lambda", "X", "", "", kNone, [](Session&, const CommandArgs& a) { return a.flag("on") ? ok() : ok(); }, false, false, false);
JAGE_EDITOR_COMMAND("terrain.a", "A", "X", "", "", kOne, &two, false, false, false);
JAGE_EDITOR_COMMAND("terrain.b", "B", "X", "", "", kTwo, &two, false, false, false);
"""
    found, count = findings({"a.cpp": source}, {})
    bad = [f for f in found if not re.search(r"x\.loose reads (deep|path) and|x\.lambda reads on and", f)]
    held, _ = findings({"a.cpp": source}, {"x.loose": {"deep", "path"}, "x.lambda": {"on"}})
    stale, _ = findings({"a.cpp": source}, {"x.loose": {"deep", "path"}, "x.lambda": {"on"}, "x.two": {"old"}, "x.gone": {"id"}})
    good = count == 6 and len(found) == 3 and not bad and not held and len(stale) == 2
    print("command_params: self test passed" if good else f"command_params: self test FAILED: {count} {found} {held} {stale}")
    return 0 if good else 1


def main(argv):
    if "--self-test" in argv:
        return self_test()
    root, _ = gate_args.parse(argv, pathlib.Path(__file__).resolve().parents[2])
    texts = {}
    for folder in ("engine", "cli", "tests"):
        for path in sorted((root / folder).rglob("*.*pp")):
            if "tests" not in path.relative_to(root).parts[1:-1]:
                texts[path.relative_to(root).as_posix()] = path.read_text(encoding="utf-8", errors="replace")
    found, count = findings(texts)
    for line in found:
        print(line)
    if count == 0:
        print("command_params: no command found")
    print(f"command_params: {count} commands, {len(found)} findings")
    return 1 if found or count == 0 else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
