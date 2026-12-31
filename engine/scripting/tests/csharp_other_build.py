"""Starts the C# test game with a library as built, for another layout of one type, and with a type the engine lacks: Jage.Runtime.dll, and the ahead-of-time player where one is given."""
import os
import shutil
import struct
import subprocess
import sys

NAME = "Parent"  # a type every engine program has, the small ahead-of-time player too


def fnv1a(name: str) -> int:
    h = 0xCBF29CE484222325
    for b in name.encode():
        h = (h ^ b) * 0x100000001B3 & 0xFFFFFFFFFFFFFFFF
    return h


def table_entry(data: bytes, layout: bytes) -> int:
    """Where the layout table holds the type: its hash with the layout hash behind it, -1 unless that is there exactly once. A layout that is not given is read from the type's getters TypeHash and LayoutHash, which follow each other in the library's code."""
    key = struct.pack("<Q", fnv1a(NAME))
    if not layout:
        getters = b"\x21" + key + b"\x2a\x2a\x21"  # ldc.i8 and ret, then the next getter's one-byte header and its ldc.i8
        if data.count(getters) != 1:
            return -1
        at = data.find(getters) + len(getters)
        layout = data[at : at + 8]
    return data.find(key + layout) if data.count(key + layout) == 1 else -1


def main() -> int:
    jage, built, out = sys.argv[1:4]
    ahead = sys.argv[4] if len(sys.argv) > 4 else ""
    shutil.rmtree(out, ignore_errors=True)
    shutil.copytree(built, out)
    library = os.path.join(out, "Jage.Runtime.dll")
    version = subprocess.run([jage, "version"], capture_output=True, text=True, check=True).stdout.split()[2]
    failed = []

    def expect(ok: bool, what: str, text: str) -> None:
        if not ok:
            failed.append(what)
            print(f"FAIL {what}\n{text}")

    def three_starts(file: str, layout: bytes, command: list[str], said: list[str]) -> bytes:
        with open(file, "rb") as f:
            original = f.read()
        at = table_entry(original, layout)
        if at < 0:
            expect(False, f"{os.path.basename(file)} holds the layout table, and {NAME} in it once", "")
            return b""

        def start(data: bytes) -> tuple[int, str]:
            with open(file, "wb") as f:
                f.write(data)
            if sys.platform == "darwin" and file != library:
                subprocess.run(["codesign", "--force", "--sign", "-", file], capture_output=True, check=True)
            r = subprocess.run(command, capture_output=True, text=True, env=dict(os.environ, JAGE_RUNTIME_ASSEMBLY=library), timeout=300)
            return r.returncode, r.stdout + r.stderr

        name = os.path.basename(file)
        rc, text = start(original)
        expect(rc == 0, f"{name} of this build starts", text)
        rc, text = start(original[: at + 8] + bytes([original[at + 8] ^ 1]) + original[at + 9 :])
        lines = [line for line in text.splitlines() if "was made for another build than this JAGE Engine " + version in line]
        expect(rc != 0 and len(lines) == 1, f"{name} with one other layout is refused in one line that names the engine", text)
        expect(all(part in line for line in lines for part in ["1 of its ", NAME + " is the first", *said]), f"the refusal of {name} says what differs and what to do", text)
        rc, text = start(original[:at] + struct.pack("<Q", fnv1a("NobodyHasThis")) + original[at + 8 :])
        expect(rc == 0, f"{name} with a type the engine lacks starts", text)
        return original[at + 8 : at + 16]

    layout = three_starts(library, b"", [jage, "script", "run", "--game", "cs", "--steps", "1"], ["Jage.Runtime.dll, written 20", "install the engine again as a whole"])
    if ahead and layout:
        # a folder of its own: csharp/bin holds the managed TestGame.dll, and on Windows the ahead-of-time game has that name too
        alone = os.path.join(out, "ahead")
        os.mkdir(alone)
        beside = [f for f in os.listdir(os.path.dirname(ahead)) if f.endswith(".dll")]
        for f in [os.path.basename(ahead), *beside]:
            shutil.copy2(os.path.join(os.path.dirname(ahead), f), alone)
        player = os.path.join(alone, os.path.basename(ahead))
        game = os.path.join(alone, "TestGame.dll") if sys.platform == "win32" else player
        three_starts(game, layout, [player, "--game", "cs", "--steps", "1"], ["install the game again as a whole"])
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
