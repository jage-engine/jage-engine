#!/usr/bin/env python3
"""Console gate: information about a console maker's hardware, figures, guidelines, SDK,
tools or dev kits lives in the console port's own repository, never in this tree. The gate fails on the names
of console makers, consoles, their code names, SDK, tools and dev kits anywhere in the checkout (every text file,
UTF-16 and UTF-32 ones by their byte order mark, without `<tree>/build` and any folder named `build` that holds a CMakeCache.txt
(engine/build is a subsystem and is read), `.git`, `node_modules`, `cache`, `.claude` and any git worktree nested in the checkout) and in every path, alone or as a word of an identifier in any case (`nvn_device`,
`kNvnDevice`, `JAGE_NvN_DEVICE`, `Ps5Target`), and
on the old console profile's name where a profile list or file name spells it; also on a reference to the internal
knowledge base or its console chapters, on a console measurement and on the forms of console guideline numbers. The names
are public; the list holds nothing else. A line that has to name one is in ALLOWED with the names it may carry and its reason: each
entry allows one line, another name on that line fails, and an entry that matches no line fails as well.
Usage: console_terms.py [--root <tree>] [<file or folder> ...] (tools/gates/gate_args.py): the engine checkout by default, another
program's tree with --root (ALLOWED holds the engine's lines only, so that tree allows none), only the named files with paths.
console_terms.py --self-test proves that a finding is found, that an allowed line passes, that a stale entry
fails and that a nested worktree is left alone."""
import os, pathlib, re, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "ci"))
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402
import gate_args  # noqa: E402

root = pathlib.Path(__file__).resolve().parents[2]
ONLY = None  # the tree-relative files and folders the arguments name (gate_args), None for the whole tree
SELF = pathlib.Path("tools/gates/console_terms.py")

WORD_START = r"(?:(?<![A-Za-z0-9])|(?<=[a-z])(?=[A-Z])|(?<=[A-Z])(?=[A-Z][a-z]))"


def spelled(*names, tail=True):
    """A name in any case, alone or as a word of an identifier: it starts after no letter or digit, upper case after lower case (`kNvnDevice`)
    or a capitalised word after upper case (`INvnDevice`); with tail, no lower case letter follows."""
    alts = "|".join(sorted((re.escape(n) for n in names), key=len, reverse=True))
    return re.compile(WORD_START + r"(?i:" + alts + r")" + (r"(?![a-z])" if tail else ""))


TERMS = [
    (re.compile(r"nintendo", re.I), "console maker"),
    (spelled("sony"), "console maker"),
    (re.compile(r"playstation", re.I), "console"),
    (spelled("xbox", tail=False), "console"),
    (re.compile(r"\bSwitch\b|(?<![A-Za-z0-9])SWITCH(?![A-Za-z0-9])|\bkSwitch|\bswitch ?[12]\b|\bswitch[-_](profile|variant|budget|port|backend|lit)\b"), "console"),
    (re.compile(r"[|,]switch\b|\bswitch[|\]]|\|\s+switch\s+\||-switch\b"), "console profile"),
    (re.compile(WORD_START + r"(?i:ps)[345](?![0-9])|(?i:psvita)"), "console"),
    (re.compile(r"scarlett|gamecore", re.I), "console"),
    (spelled("orbis", "prospero", "durango", "lockhart", "psvr"), "console code name"),
    (re.compile(r"joy-?con|dual ?sense|dual ?shock", re.I), "console controller"),
    (spelled("tegra"), "console hardware"),
    (spelled("maxwell"), "console hardware"),
    (spelled("nvn", "glslc", "edev", "sdev", "eShop", "gnm", "gnmx", "pssl", "gxdk", "lotcheck"), "console SDK, tool, dev kit or store"),
    (spelled("xdk"), "console SDK, tool, dev kit or store"),
    (re.compile(r"\bsce[A-Z][a-z]|\bnn::"), "console SDK, tool, dev kit or store"),
    (re.compile(r"gamekb|game[- ]?dev[- ]?kb|console[-_ ]?porting", re.I), "knowledge-base reference"),
    (re.compile(r"\b(?:consoles?|ports?)(?:'s)? (?:[a-z]+ )?(?:measured|measurements?|figures|timings?|statistics)\b|\bmeasured (?:on|by) (?:a|the) (?:console|port)\b|\bdev ?kit (?:measurements?|timings?|figures)\b", re.I), "console measurement"),
    (re.compile(r"\b[Ll]ot[- ][Cc]heck|\bTRC\b|\bTCR\b|\bXR-\d{3}\b"), "console guideline reference"),
]

# a path in lower case: a name at the start of a word of a file or folder name (`nvndevice.cpp`)
PATH_NAMES = re.compile(r"(?<![a-z0-9])(?:nintendo|sony|playstation|xbox|scarlett|gamecore|orbis|prospero|durango|lockhart|psvr|psvita|ps[345](?![0-9])|joy-?con|dualsense|dualshock|"
                        r"tegra|maxwell|nvn|glslc|edev|sdev|eshop|gnmx?|pssl|gxdk|lotcheck|xdk)")
# a name of several words matches as whole tokens joined by a case or digit change or one of - _ . and space (manual 01)
TOKEN = re.compile(r"[A-Z]+(?=[A-Z][a-z])|[A-Z]?[a-z]+|[A-Z]+|[0-9]+")
GAP = {"", "-", "_", ".", " "}
CON, PAD, CODE, KB, MEASURE, RULE = "console", "console controller", "console code name", "knowledge-base reference", "console measurement", "console guideline reference"
MEASURE_WORDS = {"measurement", "measurements", "timing", "timings", "figures"}
# (token sets, kind, start rule): "letter" starts after no letter, digit, - _ or . and joins by - or space; "word" after no letter, digit, _ or .
SEQUENCES = [
    (({"x"}, {"box", "boxes"}), CON, "letter"),
    (({"play"}, {"station", "stations"}), CON, None),
    (({"ps"}, {"3", "4", "5"}), CON, "number"),
    (({"ps"}, {"vita"}), CON, None),
    (({"switch"}, {"2"}), CON, "digit"),
    (({"switch"}, {"1"}), CON, "word"),
    (({"ps"}, {"vr"}), CODE, None),
    (({"joy"}, {"con", "cons"}), PAD, None),
    (({"dual"}, {"sense", "senses", "shock", "shocks"}), PAD, None),
    (({"e"}, {"shop", "shops"}), "console SDK, tool, dev kit or store", "letter"),
    (({"game"}, {"kb"}), KB, None),
    (({"game"}, {"dev"}, {"kb"}), KB, None),
    (({"gamedev"}, {"kb"}), KB, None),
    (({"console"}, {"porting"}), KB, None),
    (({"dev"}, {"kit", "kits"}, MEASURE_WORDS), MEASURE, None),
    (({"devkit", "devkits"}, MEASURE_WORDS), MEASURE, None),
    (({"lot"}, {"check", "checks"}), RULE, None),
]
BY_FIRST = {}
for _row in SEQUENCES:
    for _word in _row[0][0]:
        BY_FIRST.setdefault(_word, []).append(_row)
# a size or ordinal glued to the switch number ends the match, another word or a run of capitals continues it
SIZE_SUFFIXES = {"d", "x", "st", "nd", "rd", "th"}
# a line without any of these holds no sequence and is not tokenised
SEQUENCE_WORDS = ("box", "station", "ps", "vita", "switch", "joy", "dual", "shop", "kb", "porting", "kit", "lot")
# after ps_N a shader profile (ps_5_0, ps_4_0_level_9_1), after ps N any shader model version (PS 5.0)
SHADER_PROFILE, SHADER_MODEL = re.compile(r"_[0-9](?![A-Za-z0-9])"), re.compile(r"\.[0-9]")


def token_hits(text):
    """(name, kind) of every token sequence in the text: the text from the first token's start to the last token's end."""
    lower = text.lower()
    if not any(w in lower for w in SEQUENCE_WORDS):
        return []
    toks = [(m.start(), m.end(), m.group(0).lower()) for m in TOKEN.finditer(text)]
    found = []
    for i, first in enumerate(toks):
        for parts, what, start in BY_FIRST.get(first[2], ()):
            seq = toks[i:i + len(parts)]
            if len(seq) < len(parts) or any(t[2] not in part for t, part in zip(seq, parts)):
                continue
            gaps = [text[x[1]:y[0]] for x, y in zip(seq, seq[1:])]
            if any(g not in GAP for g in gaps):
                continue
            before, end = text[seq[0][0] - 1] if seq[0][0] > 0 else "", seq[-1][1]
            if start == "letter" and ((before != "" and (before.isalnum() or before in "-_.")) or any(g not in ("-", " ") for g in gaps)):
                continue
            if start == "word" and before != "" and (before.isalnum() or before in "_."):
                continue
            glued = TOKEN.match(text, end)
            if start in ("word", "digit") and glued and (glued.group(0) in SIZE_SUFFIXES or (len(glued.group(0)) == 1 and glued.group(0).isupper())):
                continue  # switch 2D, switch 2x, switch 1st
            if start == "number" and ((gaps == ["_"] and SHADER_PROFILE.match(text, end)) or SHADER_MODEL.match(text, end)):
                continue
            found.append((text[seq[0][0]:end], what))
    return found


# base64 digests (lock files) are no words
DIGESTS = re.compile(r"sha(?:1|256|384|512)-[A-Za-z0-9+/=]+")

# (path, text the allowed line contains, the names it may carry, why the line may name them)
SHADER_GRAPH_SWITCH = "the shader graph's logic node named Switch, not a console"
SHADOW_PASS_SWITCH = "the shader graph's node named Shadow Pass Switch, not a console"
ALLOWED = [
    ("engine/shadergraph/src/nodes_utility.cpp", 'n.name = "Switch"', ("Switch",), SHADER_GRAPH_SWITCH),
    ("docs/manual/21-shadergraph.md", "the Scene and Camera nodes, Switch, ...", ("Switch",), SHADER_GRAPH_SWITCH),
    ("engine/shadergraph/src/nodes_utility.cpp", 'n.name = "ShadowPassSwitch"', ("Switch",), SHADOW_PASS_SWITCH),
    ("docs/manual/21-shadergraph.md", "**A shadow of its own.** The node Shadow Pass Switch", ("Switch",), SHADOW_PASS_SWITCH),
]

TEXT_EXTS_SKIPPED = {".png", ".jpg", ".jpeg", ".ktx", ".ktx2", ".rgba", ".bin", ".exr", ".hdr", ".wav", ".ogg", ".opus", ".fbx", ".glb", ".zip", ".gz", ".ttf", ".otf", ".icns", ".ico"}
BOMS = ((b"\xff\xfe\0\0", "utf-32-le"), (b"\0\0\xfe\xff", "utf-32-be"), (b"\xff\xfe", "utf-16-le"), (b"\xfe\xff", "utf-16-be"))


def source_files(base):
    """Files below base, without the skipped folders, a build tree and a git worktree or repository nested in the checkout (gate_args.walk_dirs)."""
    for folder, dirs, names in os.walk(base):
        here = pathlib.Path(folder)
        dirs[:] = gate_args.walk_dirs(base, here, dirs)
        for name in sorted(names):
            if ONLY is not None and not gate_args.kept((here / name).relative_to(base).as_posix(), ONLY):
                continue
            yield here / name


def read_text(path):
    if path.suffix.lower() in TEXT_EXTS_SKIPPED:
        return None
    try:
        data = path.read_bytes()
    except OSError:
        return None
    for bom, encoding in BOMS:
        if data.startswith(bom):
            return data[len(bom):].decode(encoding, errors="replace")
    if b"\0" in data[:8192]:
        return None
    return data.decode("utf-8", errors="replace")


def scan(base, allowed):
    found, lines_of = [], {}
    for path in source_files(base):
        rel = path.relative_to(base)
        if rel == SELF:
            continue
        named = ([(m.group(0), what) for pattern, what in TERMS for m in pattern.finditer(rel.as_posix())] + [(m.group(0), "console") for m in PATH_NAMES.finditer(rel.as_posix().lower())]
                 + token_hits(rel.as_posix()))
        if named:
            found.append(f"{rel.as_posix()}: {named[0][1]} named in the path ({named[0][0]})")
        text = read_text(path)
        if text is None:
            continue
        mine = [(i, part, names) for i, (p, part, names, _) in enumerate(allowed) if p == rel.as_posix()]
        for n, line in enumerate(text.split("\n"), 1):
            words = DIGESTS.sub("", line)
            hits = [(m.group(0), what) for pattern, what in TERMS for m in pattern.finditer(words)] + token_hits(words)
            if not hits:
                continue
            entries = [(i, names) for i, part, names in mine if part in line]
            for i, _ in entries:
                lines_of.setdefault(i, []).append(n)
            ok = set()
            for _, names in entries:
                ok |= set(names)
            for name, what in hits:
                if name not in ok:
                    found.append(f"{rel.as_posix()}:{n}: {what} named ({name})")
                    break
    for i, (p, part, _, _) in enumerate(allowed):
        if i not in lines_of:
            found.append(f"{p}: allowed line no longer found ({part})")
        elif len(lines_of[i]) > 1:
            found.append(f"{p}:{lines_of[i][1]}: allowed line found again, an entry allows one line ({part})")
    return found


def self_test():
    with temp_dir("console-terms") as tmp:
        base = pathlib.Path(tmp)
        files = (("a.md", "runs on the Nintendo Switch\n"), ("b.cpp", 'kind == "Switch"\nint flexbox;\n'), ("c.py", "switch (x) { }\n"),
                 ("nested/d.md", "Xbox\n"), ("nested/.git", "gitdir: elsewhere\n"), (".claude/worktrees/x/e.md", "PS5\n"),
                 ("build/f.md", "Tegra\n"), ("tools/y/build/CMakeCache.txt", "x\n"), ("tools/y/build/m.md", "Xbox\n"), ("engine/build/src/p.cpp", "// Nintendo\n"), ("g.slang", "#if JAGE_PROFILE_SWITCH\n"), ("h.cpp", "int nvn_device;\nauto t = Ps5Target;\n"),
                 ("i.cpp", 'puts("[--profile desktop|mobile|switch]");\n'), ("j.cpp", 'n == "Switch" // Nintendo\nn == "Switch"\n'))
        for rel, text in files:
            (base / rel).parent.mkdir(parents=True, exist_ok=True)
            (base / rel).write_text(text, encoding="utf-8")
        (base / "k.cs").write_bytes("// built for the PlayStation\n".encode("utf-16"))
        got = scan(base, [("b.cpp", 'kind == "Switch"', ("Switch",), "test"), ("gone.cpp", "Switch", ("Switch",), "test"), ("j.cpp", 'n == "Switch"', ("Switch",), "test")])
    want = ["a.md:1: console maker named (Nintendo)", "g.slang:1: console named (SWITCH)", "h.cpp:1: console SDK, tool, dev kit or store named (nvn)", "h.cpp:2: console named (Ps5)",
            "i.cpp:1: console profile named (|switch)", "j.cpp:1: console maker named (Nintendo)", "k.cs:1: console named (PlayStation)",
            "engine/build/src/p.cpp:1: console maker named (Nintendo)",
            "gone.cpp: allowed line no longer found (Switch)", "j.cpp:2: allowed line found again, an entry allows one line (n == \"Switch\")"]
    print("console_terms self-test " + ("passed" if got == want else f"FAILED: {got} against {want}"))
    return got == want


def self_test_identifiers():
    with temp_dir("console-terms") as tmp:
        base = pathlib.Path(tmp)
        files = (("q.cpp", "auto d = kNvnDevice;\n"), ("r.cpp", "#define JAGE_NvN_DEVICE 1\n"), ("s.cpp", "int assignment, integrate, kXboxPad;\n"),
                 ("NintendoBackend.cpp", "int x;\n"), ("t/xbox/u.bin", "\0\0"), ("v.cpp", "int flexbox, signment, reGnmx;\n"),
                 ("w.cpp", "IXboxPad x;\nINvnDevice y;\nxboxone z;\n"), ("nvndevice.cpp", "int a3xdk9, Q9NvN;\n"), ("x.yaml", "integrity: sha512-aNvnXboxPs5Q==\n"))
        for rel, text in files:
            (base / rel).parent.mkdir(parents=True, exist_ok=True)
            (base / rel).write_text(text, encoding="utf-8")
        got = scan(base, [])
    want = ["NintendoBackend.cpp: console maker named in the path (Nintendo)", "nvndevice.cpp: console named in the path (nvn)", "q.cpp:1: console SDK, tool, dev kit or store named (Nvn)",
            "r.cpp:1: console SDK, tool, dev kit or store named (NvN)", "s.cpp:1: console named (Xbox)", "v.cpp:1: console SDK, tool, dev kit or store named (Gnmx)",
            "w.cpp:1: console named (Xbox)", "w.cpp:2: console SDK, tool, dev kit or store named (Nvn)", "w.cpp:3: console named (xbox)",
            "t/xbox/u.bin: console named in the path (xbox)"]
    print("console_terms identifier self-test " + ("passed" if got == want else f"FAILED: {got} against {want}"))
    return got == want


def self_test_references():
    with temp_dir("console-terms") as tmp:
        base = pathlib.Path(tmp)
        files = (("l.md", "see the GameKB section 3.1\n"), ("m.slang", "// a load (console-porting 2.4)\n"), ("n.md", "a console port measured it\n"),
                 ("o.md", "TRC 0000 and lot check\n"), ("p.md", "the import measured 3 ms, the port count\n"), ("q.md", "measured on a console\n"), ("r.md", "the port's figures\n"), ("s.md", "a console's compiler statistics\n"))
        for rel, text in files:
            (base / rel).write_text(text, encoding="utf-8")
        got = scan(base, [])
    want = ["l.md:1: knowledge-base reference named (GameKB)", "m.slang:1: knowledge-base reference named (console-porting)", "n.md:1: console measurement named (console port measured)",
            "o.md:1: console guideline reference named (TRC)", "q.md:1: console measurement named (measured on a console)", "r.md:1: console measurement named (port's figures)",
            "s.md:1: console measurement named (console's compiler statistics)"]
    print("console_terms reference self-test " + ("passed" if got == want else f"FAILED: {got} against {want}"))
    return got == want


def self_test_tokens():
    """Every two-part name, its separated forms, near misses and limits: each text line and path in the bucket the token rule puts it."""
    caught = ('XBOX_360', 'x-box-360', 'Play_Station', 'play.station', 'PLAY-STATION', 'kPlay_Station', 'PS_5', 'PS.5', 'PS-4', 'PS 3', 'Ps_Vita',
        'PS VITA', 'ps-vita', 'ps_vr', 'PS VR2', 'ps-vr-2', 'PS_VR', 'Switch_2', 'Switch-2', 'Switch.2', 'Switch 2', 'SWITCH_2', 'SWITCH-2',
        'switch_2', 'switch.1', 'Switch2', 'SWITCH2', 'Joy-Con', 'joy_con', 'joy.con', 'JOY CON', 'joy-cons', 'Dual_Sense', 'DUAL SENSE',
        'dual.shock', 'Dual Shock 4', 'E SHOP', 'e shop', 'Lot_Check', 'lot.check', 'LOT_CHECK', 'LOT-CHECK', 'LOT CHECK', 'Lot Check',
        'jage_lot_check', 'kLot_Check', 'kLotCheck', 'game_kb', 'game-kb', 'game kb', 'game_dev_kb', 'gamedev_kb', 'game.dev.kb', 'GameDev KB',
        'console.porting', 'console_porting', 'dev-kit measurements', 'dev_kit timings', '10 ps 5 ns', 'playStation_x', 'dual sense amplifier',
        'dual shockwave', 'joyconnect', 'a lot checks out', 'lot checking', 'switch_1', 'case switch 1', 'switch.2', 'context switch 1', 'ps.vr',
        'ps vr', 'x-box', 'an x box', '(x-box)', "'x box'", 'X-BOX', 'X BOX 360', 'x-boxes', 'axis x box', 'half x box extent',
        'swap x box and y box', 'min x-box', 'xBox', 'XBox', 'kXbox', 'e-shop', 'E-Shop', 'the e shop', 'e-shops', 'E-SHOPS', 'type e shop', 'eShop',
        'eshop', 'ESHOP_ID', 'ps_5', 'ps_5_x', 'ps_5_', 'ps-5_0', 'ps 5_0', 'ps.5_0', 'PS5', 'ps5', 'PS5_0', 'PS5_1', 'ps5_60fps', 'PS5_4K',
        'PS4_1080p', 'bench_ps5_60.csv', 'kPs5_2', 'PS5_2024', 'ps5_0', 'Ps5Target', 'PS5_PRO', 'ps5_pro', 'ps_3', 'ps_3 = make()', 'ps-3d', 'ps.4',
        'numPs 3', 'PS 4', 'ps4', 'ps vita', 'PS_VITA', 'ps.vita', 'psvita', 'PS-VR', 'PS_VR2', 'psvr', 'kPsVr', 'play station', 'playstationary',
        'play stations', 'joy con', 'Joy-Cons', 'joy cons', 'JOY_CONS', 'joy_cons', 'Joy.Cons', 'joycons', 'Dual Senses', 'dual-shocks',
        'DualShocks', 'dual senses', 'dual shock absorbers', 'dual shocks', 'dual sensed', 'joy_cons_list', 'joy_con_l', 'kJoy_Con', 'jage_joy_con',
        'JoyCon', 'kJoyCons', 'JoyConfig', 'joyconfig', 'gamekb', 'GameKB', 'Game-KB', 'game.kb', 'game dev kb', 'gamedevkb', 'game.kbState',
        'console porting', 'ConsolePorting', 'console porting_guide', 'console.portingLayer', 'dev kit measurements', 'devkit timings',
        'dev.kit figures', 'DevKit measurement', 'dev_kit_timings', 'dev_kit_figures', 'jage_dev_kit_timings', 'kDevKit timings', 'devkit-timings',
        'dev kits timings', 'dev kit timing_scope', 'a dev kit figures out', 'lot check', 'LotCheck', 'LOTCHECKS', 'lot checks', 'Lot Checks',
        'a lot check boxes', 'a lot.Check it', 'parking_lot_check', 'switch2', 'switch-2', 'auto switch_1 = 0;', 'jage_switch_2', 'is_switch_2',
        'IsSwitch2', 'PlatformSwitch2', 'Platform.Switch2', 'JAGE_SWITCH_2', 'Switch 1.5', 'switch-1-of-n', 'X-Box', 'x box', 'play-station',
        'Play Station', 'ps-5', 'PS 5', 'dual-sense', 'dual-shock', 'Joy Con', 'lot-check', 'ps_vr_2', 'PS_VR_2', 'JAGE_PS_VR_2', 'ps_vr_2_sense',
        'PS_VITA_3', 'PS_5_4K', 'ps_5_60fps', 'PS_4_1080p', 'bench_ps_5_60.csv', 'light_switch_2', 'KillSwitch2', 'mode_switch_2', 'IsSwitch2Target',
        'Switch2Backend', 'Switch2GPU', 'Switch2RHI', 'Switch2SDK', 'SWITCH2SDK_ROOT', 'switch2backend')
    clean = ('x--box', 'x - box', 'X_Box', 'X.Box', 'x_box_one', 'kX_Box', 'jage_x_box_pad', 'play  station', 'play- station', 'ps__5', 'ps - 5',
        'switch__2', 'Joy  Con', 'dual--sense', 'Game_Core', 'game-core', 'GAME CORE', 'game.core', 'E_Shop', 'e.shop', 'kE_Shop', 'lot  check',
        'XR 045', 'XR_045', 'XR045', 'x/box', 'ps/5', 'play/station', 'dual/sense', 'box', 'inbox', 'mailbox', 'max_box', '2x box filter',
        'a 4x box downsample', 'bbox', 'aabb_x box', 'p.x box', 'min_x_box', 'x.box', 'v.x, box.min', 'hitbox', 'checkbox', 'tool-box', 'px box',
        'ps -5', 'steps 5', 'fps 5', 'FPS 5', 'tps_5', 'ps_5_0', 'ps_5_1', 'ps_4_0', 'ps_3_0', '-profile ps_5_0', 'eps 3', 'eps_4', 'maps 3', 'ps 6',
        'ps: 5', 'ps 50', 'display station', 'play stationary', 'replay station', 'gameplay station', 'play state', 'play_state', 'dual core',
        'dual sensor', 'dual_sensors', 'dual-source', 'dual_shader', 'joy_count', 'joy_connected', 'joy_config', 'joy.connected',
        'enjoy consistent frames', 'enjoy content', 'joy control', 'joy_controller', 'game core loop', 'game_core', 'TestGame.Core',
        'namespace Game.Core;', 'jage_game_core', 'game cores', 'minigame core', 'engine/game/core', 'game-core systems', 'game coroutine',
        'game.coroutine', 'game_coroutines', 'e.shop_id', 'e_shop', 'the shop', 'e.shopId', 'state.shop', 'e->shop', 'slot check', 'slot_check',
        'pilot check', 'plot.check', 'a lot. Check the', 'a lot. Checked', 'switch (x)', 'light_switch_1', 'bswitch 2', 'maps vital', 'props_vital',
        'eps_vr', 'XR 100', 'OpenXR 1.0', 'game dev', 'console port', 'x_box', 'X_BOX', 'kX-Box', 'jage_x-box', 'the.x-box', 'v.x box',
        'tar -x box.tar', 'x- box', 'e-shopping', 'grep -e shop', 'jage play -e shop_scene', 'kE-Shop', 'E_SHOP', 'E.Shop', 'one shop', 'PS_5_0',
        'ps_4_0_level_9_1', 'ps 3.5', 'ps_30', 'vs_5_0', 'ps_6', 'keeps vital state', 'drops vitality', 'props.vitality', 'caps_vitamin', 'ps_vrs',
        'PS_VRS', 'PS_VRS_RATE', 'maps vr', 'psvrs', 'play_stationary', 'joy_const', 'joy_console', 'enjoy cons', 'enjoy con', 'JOY_CONFIG',
        'JOY_CONNECTED', 'JOY_CONTROLLER', 'JAGE_JOY_CONFIG', 'DUAL_SENSOR', 'DUAL_SENSORS', 'DUAL_SHOCKWAVE', 'Joy_Config', 'Joy Config',
        'Dual Sensor', 'game  kb', 'game/kb', 'game_kbd', 'game_kbd_state', 'game kbm controls', 'per game kB', 'the game kbps', 'minigame_kb',
        'ingame kb', 'game kbytes', 'console  porting', "dev kit's timings", 'dev kit measured', 'dev  kit timings', 'dev kit', 'dev_kit', 'devkit',
        'LotChecker', 'LOT_CHECKER', 'LOT_CHECKING', 'SLOT_CHECK', 'kSlotCheck', 'Slot_Check', 'plot check', 'pilot_check', 'a lot. Check',
        'lot/check', 'switch12', 'switch 2x', 'switch_2x', 'switch_20', 'switch 3', 'kill $(ps -5 | head)', 'Steam Deck', 'Game.Core',
        'PS 5.0 or higher', 'PS 4.1', 'switch 2D and 3D view', 'switch_2d', 'Switch2D', 'switch 1st', 'switch 2nd', 'switch2x', 'Switch2DView',
        'switch_2d_view', 'switch 3rd', 'switch 4th')
    caught_paths = ('x box/a.cpp', 'ps 5/a', 'psvrdevice.cpp', 'dual sensepad.cpp', 'switch_2/a.cpp', 'Switch_2/a.cpp', 'switch2_backend.cpp',
        'lot check.md', 'lot checklist.md', 'my x-box.txt', 'joy con.txt', 'x box/a', 'x-box/a', 'my x box.txt', 'play station/a',
        'play_station.cpp', 'ps 5.txt', 'ps_3.slang', 'ps5_60fps.csv', 'bench_ps5_4k.csv', 'ps4_1080p.png', 'ps vita/a', 'joy-connected.md',
        'joyconfig.h', 'dual sense.md', 'dual shockwave.png', 'lot checking.md', 'game kb.md', 'game_kb/a.md', 'console porting.md',
        'dev kit timings.md', 'switch 2/a', 'Switch.2/a', 'engine/rhi/switch2device.cpp', 'cmake/JageSwitch2SDK.cmake', 'engine/xr/ps_vr_2.cpp',
        'dual_sense/c.txt', 'Switch_2/c.txt')
    clean_paths = ('x_box/a.cpp', 'x/box/a.cpp', 'ps/5/a.cpp', 'ps vrdevice.cpp', 'ps_vrdevice.cpp', 'e shopdata.txt', 'e_shopdata.txt',
        'dual_sensepad.cpp', 'play/station/a', 'engine/game/core/a.cpp', 'engine/game_core/a.cpp', 'game core/a', 'lot_checklist.md', 'joy__con.txt',
        'x--box.txt', 'tools/mailbox.py', 'ps_5_0.hlsl', 'e_shop.cs', 'docs/steps.5.md', 'maps.5.txt', 'ps vrdevice/c.txt', 'e shopdata/c.txt',
        'x_box/a', '2x box.png', 'maps vital.txt', 'joy_config.h', 'engine/input/src/joy_config.cpp', 'joy_controller.cpp', 'dual_sensor.cpp',
        'ps_vrs.slang', 'maps_vr.txt', 'play_stationary.anim', 'lot_checker.py', 'docs/steps 5.md', 'a b/eps 3.txt', 'notes/x  box.txt', 'ps  5.txt',
        'x_box/c.txt', 'joy_config/c.txt', 'x/box/c.txt')
    with temp_dir("console-terms") as tmp:
        base = pathlib.Path(tmp)
        (base / "caught.md").write_text("".join(t + "\n" for t in caught), encoding="utf-8")
        (base / "clean.md").write_text("".join(t + "\n" for t in clean), encoding="utf-8")
        for bucket, rels in (("c", caught_paths), ("n", clean_paths)):
            for i, rel in enumerate(rels):
                (base / f"{bucket}{i}" / rel).parent.mkdir(parents=True, exist_ok=True)
                (base / f"{bucket}{i}" / rel).write_text("x\n", encoding="utf-8")
        got = scan(base, [])
    lines = {int(g.split(":")[1]) for g in got if g.startswith("caught.md:")}
    wrong = [f"missed: {t}" for n, t in enumerate(caught, 1) if n not in lines] + [f"hit: {g}" for g in got if g.startswith("clean.md:")]
    for bucket, rels, want in (("c", caught_paths, True), ("n", clean_paths, False)):
        for i, rel in enumerate(rels):
            hit = any(g.startswith(f"{bucket}{i}/{rel}: ") and "in the path" in g for g in got)
            if hit != want:
                wrong.append(f"{'missed' if want else 'hit'} path: {rel}")
    print("console_terms token self-test " + ("passed" if not wrong else f"FAILED: {wrong}"))
    return not wrong


if "--self-test" in sys.argv[1:]:
    results = [self_test(), self_test_identifiers(), self_test_references(), self_test_tokens()]
    sys.exit(0 if all(results) else 1)
engine = root
root, ONLY = gate_args.parse(sys.argv[1:], root)
# the allowed lines are the engine's: another program's tree allows none
found = gate_args.keep(scan(root, ALLOWED if root == engine else []), ONLY)
for line in found:
    print(line)
sys.exit(1 if found else 0)
