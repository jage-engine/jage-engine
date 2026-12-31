"""No player's link line names a library of the developer's machine or its editor, and no two links write one import library or PDB (manual 28, "Downloads and archives").

Usage: check_player_links.py <build tree>   reads <build tree>/build.ninja
       check_player_links.py --self-test
"""
import os
import re
import sys

HOST_ONLY = ("jage_host_tools", "jage_export_feed", "jage_animation_rewind")
PLAYER_NAMES = ("jage-player", "jage-player.exe")


def statements(text):
    """Each build statement of a ninja file with its indented variables, line continuations joined."""
    text = re.sub(r"\$\r?\n\s*", " ", text)
    out, current = [], None
    for line in text.splitlines():
        if line.startswith("build "):
            current = [line]
            out.append(current)
        elif current is not None and line.startswith((" ", "\t")):
            current.append(line)
        else:
            current = None
    return ["\n".join(s) for s in out]


def links_of(text):
    """The link statements of executables and shared libraries, keyed by each output."""
    found = {}
    for s in statements(text):
        head = s.split("\n", 1)[0]
        colon = re.search(r"(?<!\$):", head)
        if colon is None:
            continue
        outputs, rest = head[len("build "):colon.start()], head[colon.end():].split()
        if not rest or "LINKER" not in rest[0]:
            continue
        for out in outputs.split():
            found[out] = s
    return found


def written_twice(links):
    """Import libraries and PDBs that several links write: ninja lists them as no output, so two links at once meet in one file."""
    writers = {}
    for s in dict.fromkeys(links.values()):  # a DLL's link has its import library as a second output
        out = min(o for o, link in links.items() if link == s)
        if "_STATIC_LIBRARY_LINKER" in s.split("\n", 1)[0]:
            continue
        for name in re.findall(r"^\s+TARGET_(?:IMPLIB|PDB) = (.+\.(?:lib|pdb))\s*$", s, re.M):
            writers.setdefault(name.replace("\\", "/").lower(), []).append(out)
    return [f"{name} is written by the links of {', '.join(sorted(outs))}" for name, outs in sorted(writers.items()) if len(outs) > 1]


def findings(text):
    every = links_of(text)
    links = {out: s for out, s in every.items() if re.split(r"[\\/]", out)[-1] in PLAYER_NAMES}
    if not links:
        return ["no link statement of a jage-player in build.ninja"], links
    bad = []
    for out, s in sorted(links.items()):
        for lib in HOST_ONLY:
            if lib in s:
                bad.append(f"{out} links {lib}")
    return bad + written_twice(every), links


def self_test():
    good = ("build engine/player/jage-player: CXX_EXECUTABLE_LINKER__jage_player_app_RelWithDebInfo a.o | engine/build/libjage_build.a $\n"
            "    engine/core/libjage_core.a\n  LINK_LIBRARIES = engine/build/libjage_build.a\n"
            "build engine/build/libjage_host_tools.a: CXX_STATIC_LIBRARY_LINKER__jage_host_tools_RelWithDebInfo archive.o\n"
            "build cli/jage: CXX_EXECUTABLE_LINKER__jage_RelWithDebInfo m.o | engine/build/libjage_host_tools.a\n")
    bad = good.replace("engine/core/libjage_core.a", "engine/build/libjage_host_tools.a")
    windows = "build player\\runtime\\jage-player.exe: CXX_EXECUTABLE_LINKER__x_Debug m.obj\n  LINK_LIBRARIES = engine\\build\\jage_export_feed.lib\n"
    apart = ("build a\\jage-player.exe: CXX_EXECUTABLE_LINKER__a_Debug m.obj\n  TARGET_IMPLIB = a\\jage-player.lib\n  TARGET_PDB = a\\p.pdb\n"
             "build b\\jage-player.exe: CXX_EXECUTABLE_LINKER__b_Debug m.obj\n  TARGET_IMPLIB = b\\jage-player.lib\n  TARGET_PDB = b\\p.pdb\n")
    dll = "build x\\p.dll x\\p.lib: CXX_SHARED_LIBRARY_LINKER__p_Debug m.obj\n  TARGET_IMPLIB = x\\p.lib\n  TARGET_PDB = x\\p.pdb\n"
    one_file = "is written by the links of a\\jage-player.exe, b\\jage-player.exe"
    checks = [
        (findings(good)[0] == [], "a player without the host libraries passes, the jage binary may link them"),
        (findings(bad)[0] == ["engine/player/jage-player links jage_host_tools"], "a continued line naming the host library fails"),
        (findings(windows)[0] == ["player\\runtime\\jage-player.exe links jage_export_feed"], "a Windows player linking the feed library fails"),
        (findings(windows.replace("jage_export_feed", "jage_animation_rewind"))[0] == ["player\\runtime\\jage-player.exe links jage_animation_rewind"], "a player that carries the figure recorder fails"),
        (findings("build a.o: CXX_COMPILER b.cpp\n")[0] == ["no link statement of a jage-player in build.ninja"], "a tree without a player fails"),
        (findings(apart + dll)[0] == [], "players with an import library and a PDB each pass, and so does a DLL whose link lists its import library"),
        (findings(apart.replace("b\\jage-player.lib", "a/jage-player.lib"))[0] == [f"a/jage-player.lib {one_file}"], "two links that write one import library fail"),
        (findings(apart.replace("b\\p.pdb", "A\\p.pdb"))[0] == [f"a/p.pdb {one_file}"], "two links that write one PDB fail"),
    ]
    for ok, what in checks:
        print(("ok    " if ok else "FAIL  ") + what)
    return 0 if all(ok for ok, _ in checks) else 1


def main(argv):
    if len(argv) == 2 and argv[1] == "--self-test":
        return self_test()
    if len(argv) != 2:
        print(__doc__)
        return 2
    path = os.path.join(argv[1], "build.ninja")
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError as e:
        print(f"cannot read {path}: {e}")
        return 1
    bad, links = findings(text)
    for out in sorted(links):
        print(f"player {out}: {'links a host library' if any(b.startswith(out + ' ') for b in bad) else 'no host library'}")
    for b in bad:
        print("FAIL  " + b)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
