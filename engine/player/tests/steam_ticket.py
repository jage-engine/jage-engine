"""Build a NativeAOT client with the test library and marshal a ticket from a stand-in callback."""
from pathlib import Path
import json
import os
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "tools", "ci"))
from test_temp import temp_dir  # noqa: E402

APP_ID = "12345"
IDENTITY = "callback-test"
TICKET_BYTES = 234
TIMEOUT_S = 1500


def fnv1a(data: bytes) -> int:
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def stand_in_ticket(identity: str) -> bytes:
    """The bytes steam_stub.c writes for an identity."""
    h = fnv1a(identity.encode("utf-8"))
    return bytes((((h >> (8 * (i & 3))) + i * 31) & 0xFF) for i in range(TICKET_BYTES))


def make_headless_runtime(src_runtime: str, dst_runtime: str, rid: str) -> None:
    shutil.copytree(src_runtime, dst_runtime)
    rt_path = os.path.join(dst_runtime, "runtime.json")
    with open(rt_path, "r", encoding="utf-8") as f:
        rt = json.load(f)
    rt["graphics"] = "none"
    if not isinstance(rt.get("aot"), dict) or not rt["aot"].get("rid"):
        rt["aot"] = {"rid": rid}
    with open(rt_path, "w", encoding="utf-8") as f:
        json.dump(rt, f, indent=2)


def build_client(jage, runtime, rid, stub, root, env):
    platform, library = {"win": ("windows", "steam_api64.dll"), "linux": ("linux", "libsteam_api.so"),
                         "osx": ("macos", "libsteam_api.dylib")}[rid.split("-")[0]]
    project = root / "project"
    native = Path("native") / rid / library
    (project / native.parent).mkdir(parents=True)
    shutil.copyfile(stub, project / native)
    (project / "scenes/main").mkdir(parents=True)
    (project / "scenes/main/scene.json").write_text(json.dumps(dict(format="jage-scene", version=1, entities=[])))
    player = dict(product_name="Ticket", bundle_identifier="org.example.ticket", steam_app_id=int(APP_ID),
                  native_libraries={rid: [native.as_posix()]})
    scene = dict(name="main", kind="scene", path="scenes/main", boot=True, persistent=False)
    (project / "project.json").write_text(json.dumps(dict(
        format="jage-project", version=1, name="Ticket", id="79ef906e616e68d8fe8b676097b6154a", documents=[scene],
        settings=dict(default_licence="proprietary", player=player), profiles=[dict(name="desktop", settings={})])))

    api = project / "api"
    fixture = Path(HERE) / "steam_standin"
    shutil.copytree(fixture / "Runtime", api)
    (project / "Directory.Build.targets").write_text("<Project />")
    dispatcher = api / "CallbackDispatcher.cs"
    code = dispatcher.read_text(encoding="utf-8")
    assert "public sealed class Callback<T>" in code and "DynamicallyAccessedMembers" not in code
    attr = ("[System.Diagnostics.CodeAnalysis.DynamicallyAccessedMembers("
            "System.Diagnostics.CodeAnalysis.DynamicallyAccessedMemberTypes.PublicConstructors | "
            "System.Diagnostics.CodeAnalysis.DynamicallyAccessedMemberTypes.NonPublicConstructors)] ")
    dispatcher.write_text(code.replace("public sealed class Callback<T>", f"public sealed class Callback<{attr}T>"), encoding="utf-8")
    symbol = "STEAMWORKS_WIN" if platform == "windows" else "STEAMWORKS_LIN_OSX"
    (api / "Steamworks.NET.csproj").write_text(f"""<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <Nullable>disable</Nullable>
    <DefineConstants>{symbol};STEAMWORKS_X64</DefineConstants>
  </PropertyGroup>
</Project>""")
    game = project / "source"
    game.mkdir()
    shutil.copyfile(fixture / "TicketClient.cs", game / "TicketClient.cs")
    csproj = game / "Ticket.csproj"
    csproj.write_text("""<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <IsAotCompatible>true</IsAotCompatible>
    <DefineConstants>$(DefineConstants);JAGE_ENGINE_SERVICES</DefineConstants>
  </PropertyGroup>
  <ItemGroup><ProjectReference Include="../api/Steamworks.NET.csproj" /></ItemGroup>
  <Import Project="$(JageCSharpDir)Jage.Game.targets" />
</Project>""")

    def run(*args):
        p = subprocess.run([jage, *args], cwd=root, env=env, stdout=subprocess.PIPE, text=True, timeout=TIMEOUT_S)
        if p.returncode:
            raise AssertionError(f"{args[0]} failed with exit {p.returncode}: {p.stdout}")
        return p.stdout

    run("assets", "scan", "--project", project)
    return json.loads(run("build", project, "--platform", platform, "--runtime", runtime,
                          "--out", root / "out", "--lock-wait", "600", "--json"))["executable"]


def main():
    jage, runtime_dir, rid, stub = sys.argv[1:]
    with temp_dir("player-steam-ticket") as tmp:
        root = Path(tmp)
        runtime = root / "runtime"
        make_headless_runtime(runtime_dir, runtime, rid)
        env = {k: v for k, v in os.environ.items() if k.upper() not in ("STEAMAPPID", "STEAMGAMEID") and not k.upper().startswith("STEAM_")}
        env.update(CI="1", JAGE_BATCH="1")
        exe = build_client(os.path.abspath(jage), runtime, rid, stub, root, env)
        result = root / "result.txt"

        def play(expected, logged_on=True):
            result.write_text("")
            start = dict(env, SteamAppId=APP_ID)
            if logged_on:
                start["JAGE_TEST_STEAM_STUB_MODE"] = f"ok:{APP_ID}"
            run = subprocess.run([exe, "--headless", "--batch-mode", "--frames", "2000", "--fixed-hz", "60", "--",
                                  "--ticket-test", result, IDENTITY, expected], env=start, cwd=root,
                                 capture_output=True, text=True, timeout=TIMEOUT_S)
            return run, result.read_text().strip()

        expected = f"{fnv1a(stand_in_ticket(IDENTITY)):08x}"
        got, text = play(expected)
        assert got.returncode == 0 and text == f"ok {TICKET_BYTES}", (got, text)
        wrong, text = play("00000001")
        assert wrong.returncode == 1 and text == f"wrong bytes {expected}", (wrong, text)
        absent, text = play(expected, False)
        assert absent.returncode == 3 and "Steam is absent" in absent.stderr and not text, (absent, text)


if __name__ == "__main__":
    main()
