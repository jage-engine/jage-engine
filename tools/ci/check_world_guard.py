#!/usr/bin/env python3
"""Every C# call that hands a world to the engine goes through the world guard (manual chapter 22, "The default world").

The functions are the X(...) entries of the function lists in engine/scripting/include/jage/scripting/abi.h; every parameter of
type JageWorld*, in any position, is a world position. In csharp/Jage.Runtime each call of such a function (through the table,
`->name(`, or through a function pointer parameter declared `delegate* unmanaged<...>` with a JageWorld* in it) passes at each
world position World.Checked: `Checked` inside World, an expression ending in `.Checked` elsewhere, which throws for a World that
holds no world instead of handing null to the engine. Any other argument there is a finding, unless ALLOWED names the call by
file and function with the reason it may pass the pointer it has. One line per finding, exit 1.
Usage: check_world_guard.py [repository root]; --self-test proves the finding and the guarded forms on a tree of its own."""
import pathlib
import re
import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402

ABI = "engine/scripting/include/jage/scripting/abi.h"
SOURCES = "csharp/Jage.Runtime"

# (file name, function): the reason the call may pass the pointer it has
ALLOWED: dict[tuple[str, str], str] = {
    ("Net.cs", "net_disconnect"): "a session's world pointer, a local the caller tests for null before the call",
    ("Net.cs", "net_remote_address"): "a session's world pointer, a local the caller tests for null before the call",
    ("Audio.cs", "voice_chat"): "operation 6 sets the process-wide voice settings and reads no world; the other operations pass Checked",
    ("Assets.cs", "load_ready"): "operation 0 asks for a group of assets, which belongs to no world",
    ("Ecs.cs", "world_live_slot"): "World's constructor reads the slot Checked tests, after its own test for null",
    ("VoiceOver.cs", "audio_say"): "the speaker's Checked pointer, null for a line that stands in no world",
    ("Physics.cs", "physics_gravity"): "default (null handle) asks for the project's gravity, which belongs to no world",
    ("Railway.cs", "module_request"): "a car is sampled from the railway its handle names, which belongs to no world; what shows one passes Checked",
    ("ModuleServices.cs", "module_request_snapshot"): "the world's Checked pointer in a local, null for a service of the process",
    ("Player.cs", "player_present_world"): "default (null handle) clears the presented-world override back to automatic selection",
}

ENTRY = re.compile(r"X\(\s*[^,()]+?\s*,\s*(\w+)\s*,\s*\(([^()]*)\)")
CALL = re.compile(r"->\s*(\w+)\s*\(")
POINTER = re.compile(r"delegate\s*\*\s*unmanaged\s*<([^>]*)>\s*(\w+)")


def world_positions(params: list[str]) -> list[int]:
    return [i for i, p in enumerate(params) if re.search(r"\bJageWorld\s*\*", p)]


def world_functions(root: pathlib.Path) -> dict[str, list[int]]:
    # every X(...) entry of the header's function lists, an entry continued over lines read as one
    text = (root / ABI).read_text(encoding="utf-8").replace("\\\n", " ")
    out = {}
    for name, params in ENTRY.findall(text):
        positions = world_positions([p.strip() for p in params.split(",")])
        if positions:
            out[name] = positions
    return out


def arguments(text: str, at: int) -> list[str]:
    args, depth, start = [], 0, at
    for i in range(at, len(text)):
        c = text[i]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            if depth == 0:
                args.append(text[start:i])
                return args
            depth -= 1
        elif c == "," and depth == 0:
            args.append(text[start:i])
            start = i + 1
    return args


def strip_comments(text: str) -> str:
    return re.sub(r"//[^\n]*", lambda m: " " * len(m.group(0)), text)


def guarded(arg: str) -> bool:
    return arg == "Checked" or arg.endswith(".Checked")


def findings(root: pathlib.Path) -> tuple[list[str], int]:
    names = world_functions(root)
    if not names:
        return [f"{ABI}: no function takes a JageWorld*; the reader no longer matches the header"], 0
    out, checked = [], 0
    for path in sorted((root / SOURCES).rglob("*.cs")):
        if "obj" in path.parts or "bin" in path.parts:
            continue
        text = strip_comments(path.read_text(encoding="utf-8"))
        calls = []
        for m in CALL.finditer(text):
            if m.group(1) in names:
                calls.append((m, m.group(1), names[m.group(1)]))
        for decl in POINTER.finditer(text):
            positions = world_positions(decl.group(1).split(",")[:-1])  # the last type argument is the return type
            if positions:
                calls += [(m, decl.group(2), positions) for m in re.finditer(r"\b" + re.escape(decl.group(2)) + r"\s*\(", text) if m.start() > decl.end()]
        for m, name, positions in calls:
            args = [" ".join(a.split()) for a in arguments(text, m.end())]
            for p in positions:
                if p >= len(args):
                    continue
                checked += 1
                if guarded(args[p]) or (path.name, name) in ALLOWED:
                    continue
                line = text.count("\n", 0, m.start()) + 1
                out.append(f"{path.relative_to(root)}:{line}: {name} argument {p + 1} is {args[p]}: pass Checked, which throws for a World without a world")
    for (file, name), reason in ALLOWED.items():
        if not reason.strip():
            out.append(f"ALLOWED {file} {name}: no reason")
    return out, checked


def self_test() -> int:
    with temp_dir("world-guard") as folder:
        root = pathlib.Path(folder)
        (root / ABI).parent.mkdir(parents=True)
        (root / ABI).write_text(
            "#define JAGE_ABI_FUNCTIONS(X) \\\n"
            "    X(uint64_t, world_entity_count, (JageWorld* world), \"entities\") \\\n"
            "    X(void, world_destroy,\\\n"
            "      (JageWorld* world), \"frees\") \\\n"
            "    X(uint64_t, cmd_instantiate, (JageCommands* c, JageWorld* world, uint64_t prefab), \"copy\") \\\n"
            "    X(uint64_t, sim_step, (JageSim* sim), \"step\")\n"
            "#define OTHER 1\n", encoding="utf-8")
        (root / SOURCES).mkdir(parents=True)
        cs = root / SOURCES / "Ecs.cs"
        guarded_text = ("long A => (long)Engine.Api->world_entity_count(Checked);\n"
                        "void B(World w) => Engine.Api->world_destroy(w.Checked);\n"
                        "ulong C(Simulation s) => Engine.Api->sim_step(s.Handle);\n"
                        "ulong D(World w) => Engine.Api->cmd_instantiate(_c, w.Checked, 1);\n"
                        "static uint T(World w, delegate* unmanaged<JageWorld*, uint, uint> fn) => fn(w.Checked, 0);\n"
                        "// Engine.Api->world_destroy(_w) in a comment\n")
        cs.write_text(guarded_text, encoding="utf-8")
        assert world_functions(root) == {"world_entity_count": [0], "world_destroy": [0], "cmd_instantiate": [1]}, world_functions(root)
        found, checked = findings(root)
        assert found == [] and checked == 4, (found, checked)
        cs.write_text(guarded_text + "long E => (long)Engine.Api->world_entity_count(_w);\nvoid F(World w) => Engine.Api->world_destroy(\n    w.Handle);\n"
                      "ulong G(World w) => Engine.Api->cmd_instantiate(_c, w.Handle, 1);\n"
                      "static uint U(World w, delegate* unmanaged<JageWorld*, uint, uint> gn) => gn(w.Handle, 0);\n"
                      "void H(JageWorld* raw) => Engine.Api->world_destroy(raw);\n", encoding="utf-8")
        found, _ = findings(root)
        assert len(found) == 5, found
        assert ":7: world_entity_count argument 1 is _w" in found[0] and ":8: world_destroy argument 1 is w.Handle" in found[1], found
        assert ":10: cmd_instantiate argument 2 is w.Handle" in found[2] and ":12: world_destroy argument 1 is raw" in found[3], found
        assert ":11: gn argument 1 is w.Handle" in found[4], found
    print("check_world_guard self-test: a world in any position, through the table or a function pointer, a raw local and a continued call found; the guarded forms and a comment pass")
    return 0


def main() -> int:
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else ".").resolve()
    found, checked = findings(root)
    for line in found:
        print(line)
    if found:
        return 1
    print(f"world guard: {checked} world arguments of the {len(world_functions(root))} engine functions that take a world, each Checked or allowed ({len(ALLOWED)} allowed)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
