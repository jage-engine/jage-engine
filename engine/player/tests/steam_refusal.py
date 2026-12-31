"""player.steam_refusal: headless refusal tests for player.steam_app_id without Steam.

Verifies both required refusals on a real built release player without a display or Steam:
1. SteamAppId=480 (Spacewar test id) is refused in a release build with a named error.
2. When Steam is absent (SteamAPI_Init fails), the client exits with a named error.
A start outside Steam ends with 0 once Steam has taken the game over.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from test_temp import temp_dir  # noqa: E402

TIMEOUT_S = 120


def run_cmd(argv: list[str], env: dict[str, str], cwd: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        argv,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=TIMEOUT_S,
        env=env,
        cwd=cwd,
    )


def make_project(root: str, app_id: int, rid: str, stub_path: str) -> None:
    os.makedirs(os.path.join(root, "scenes", "Main"), exist_ok=True)
    native_rel = f"native/{rid}/{os.path.basename(stub_path)}"
    native_dst = os.path.join(root, *native_rel.split("/"))
    os.makedirs(os.path.dirname(native_dst), exist_ok=True)
    shutil.copy2(stub_path, native_dst)
    project = {
        "format": "jage-project",
        "version": 1,
        "name": "SteamGateTest",
        "documents": [
            {"name": "Main", "kind": "scene", "path": "scenes/Main", "boot": True, "persistent": False}
        ],
        "settings": {
            "default_licence": "proprietary",
            "player": {
                "product_name": "SteamGateTest",
                "bundle_identifier": "de.silentfuture.jage-test.steamgate",
                "steam_app_id": app_id,
                "native_libraries": {rid: [native_rel]},
            },
        },
        "profiles": [{"name": "desktop", "settings": {}}],
    }
    with open(os.path.join(root, "project.json"), "w", encoding="utf-8") as f:
        json.dump(project, f, indent=2)
    scene = {"format": "jage-scene", "version": 1, "entities": []}
    with open(os.path.join(root, "scenes", "Main", "scene.json"), "w", encoding="utf-8") as f:
        json.dump(scene, f, indent=2)


def make_headless_runtime(src_runtime: str, dst_runtime: str, rid: str) -> None:
    shutil.copytree(src_runtime, dst_runtime)
    rt_path = os.path.join(dst_runtime, "runtime.json")
    with open(rt_path, "r", encoding="utf-8") as f:
        rt = json.load(f)
    rt["graphics"] = "none"
    if "aot" not in rt or not isinstance(rt["aot"], dict) or not rt["aot"].get("rid"):
        rt["aot"] = {"rid": rid}
    with open(rt_path, "w", encoding="utf-8") as f:
        json.dump(rt, f, indent=2)


def find_executable(out_dir: str, exe_suffix: str) -> str:
    for entry in os.listdir(out_dir):
        if entry.endswith(".app"):
            macos_dir = os.path.join(out_dir, entry, "Contents", "MacOS")
            for name in os.listdir(macos_dir):
                candidate = os.path.join(macos_dir, name)
                if os.path.isfile(candidate) and not name.endswith(".dylib"):
                    return candidate
    return os.path.join(out_dir, f"jage-player{exe_suffix}")


def clean_env(home_dir: str) -> dict[str, str]:
    env = {
        k: v
        for k, v in os.environ.items()
        if k.upper() not in ("STEAMAPPID", "STEAMGAMEID", "JAGE_TEST_STEAM_STUB_MODE", "JAGE_USER_CACHE_DIR", "JAGE_USER_DATA_DIR")
    }
    env["CI"] = "1"
    env["JAGE_BATCH"] = "1"
    env["HOME"] = home_dir
    env["USERPROFILE"] = home_dir
    env["XDG_CACHE_HOME"] = os.path.join(home_dir, "cache")
    env["XDG_DATA_HOME"] = os.path.join(home_dir, "data")
    env["LOCALAPPDATA"] = os.path.join(home_dir, "local")
    env["APPDATA"] = os.path.join(home_dir, "roaming")
    return env


def run_refusal_cases(
    jage_bin: str,
    runtime_dir: str,
    platform_name: str,
    rid: str,
    exe_suffix: str,
    stub_path: str,
    only_case: str | None = None,
) -> None:
    with temp_dir("player-steam-refusal") as tmp:
        rt = os.path.join(tmp, "runtime")
        make_headless_runtime(runtime_dir, rt, rid)
        proj = os.path.join(tmp, "project")
        make_project(proj, 446170, rid, stub_path)
        home = os.path.join(tmp, "home")
        os.makedirs(home, exist_ok=True)
        base_env = clean_env(home)

        scan = run_cmd([jage_bin, "assets", "scan", "--project", proj], base_env, tmp)
        if scan.returncode != 0:
            raise AssertionError(f"assets scan failed ({scan.returncode}): {scan.stdout}{scan.stderr}")

        out = os.path.join(tmp, "out-release")
        build = run_cmd(
            [jage_bin, "build", proj, "--platform", platform_name, "--runtime", rt, "--out", out],
            base_env,
            tmp,
        )
        if build.returncode != 0:
            raise AssertionError(f"release jage build failed ({build.returncode}): {build.stdout}{build.stderr}")
        exe = find_executable(out, exe_suffix)

        if only_case in (None, "refuse_480"):
            env_480 = dict(base_env, SteamAppId="480")
            p480 = run_cmd([exe, "--headless", "--batch-mode", "--frames", "1", "--fixed-hz", "60"], env_480, tmp)
            if p480.returncode != 3 or "SteamAppId=480" not in p480.stderr or "446170" not in p480.stderr:
                raise AssertionError(
                    f"refuse_480 failed: expected exit 3 naming SteamAppId=480 and 446170, got exit {p480.returncode}\n"
                    f"stdout={p480.stdout!r}\nstderr={p480.stderr!r}"
                )

            appid_dir = os.path.join(tmp, "cwd-480")
            os.makedirs(appid_dir, exist_ok=True)
            with open(os.path.join(appid_dir, "steam_appid.txt"), "w", encoding="utf-8") as f:
                f.write("480\n")
            pfile = run_cmd([exe, "--headless", "--batch-mode", "--frames", "1", "--fixed-hz", "60"], base_env, appid_dir)
            if pfile.returncode != 3 or "SteamAppId=480" not in pfile.stderr or "steam_appid.txt" not in pfile.stderr:
                raise AssertionError(
                    f"refuse_480 steam_appid.txt failed: expected exit 3 naming SteamAppId=480 and steam_appid.txt, got exit {pfile.returncode}\n"
                    f"stdout={pfile.stdout!r}\nstderr={pfile.stderr!r}"
                )

            env_wrong = dict(base_env, SteamAppId="999")
            pwrong = run_cmd([exe, "--headless", "--batch-mode", "--frames", "1", "--fixed-hz", "60"], env_wrong, tmp)
            if pwrong.returncode != 3 or "SteamAppId=999" not in pwrong.stderr or "446170" not in pwrong.stderr:
                raise AssertionError(
                    f"refuse_mismatch failed: expected exit 3 naming SteamAppId=999 and 446170, got exit {pwrong.returncode}\n"
                    f"stdout={pwrong.stdout!r}\nstderr={pwrong.stderr!r}"
                )

        if only_case in (None, "steam_absent"):
            pabsent = run_cmd([exe, "--headless", "--batch-mode", "--frames", "1", "--fixed-hz", "60"], base_env, tmp)
            if pabsent.returncode != 3 or "Steam is absent" not in pabsent.stderr or "SteamAPI_Init failed" not in pabsent.stderr or "446170" not in pabsent.stderr:
                raise AssertionError(
                    f"steam_absent (no env) failed: expected exit 3 naming 'Steam is absent', 'SteamAPI_Init failed', and 446170, got exit {pabsent.returncode}\n"
                    f"stdout={pabsent.stdout!r}\nstderr={pabsent.stderr!r}"
                )
            if "unknown key" in pabsent.stderr:
                raise AssertionError(f"player.steam_app_id is a key the player section knows, yet the start warns of it:\nstderr={pabsent.stderr!r}")

            env_match = dict(base_env, SteamAppId="446170")
            pabsent2 = run_cmd([exe, "--headless", "--batch-mode", "--frames", "1", "--fixed-hz", "60"], env_match, tmp)
            if (
                pabsent2.returncode != 3
                or "Steam is absent" not in pabsent2.stderr
                or "SteamAPI_Init failed" not in pabsent2.stderr
                or "NoSteamClient" not in pabsent2.stderr
            ):
                raise AssertionError(
                    f"steam_absent (matching env) failed: expected exit 3 naming 'Steam is absent', 'SteamAPI_Init failed', and 'NoSteamClient', got exit {pabsent2.returncode}\n"
                    f"stdout={pabsent2.stdout!r}\nstderr={pabsent2.stderr!r}"
                )

        if only_case is None:
            # Release build configured with Spacewar app id 480 is refused at build time.
            proj_480 = os.path.join(tmp, "project-480")
            make_project(proj_480, 480, rid, stub_path)
            run_cmd([jage_bin, "assets", "scan", "--project", proj_480], base_env, tmp)
            b480 = run_cmd(
                [jage_bin, "build", proj_480, "--platform", platform_name, "--runtime", rt, "--out", os.path.join(tmp, "out-480")],
                base_env,
                tmp,
            )
            if b480.returncode == 0 or "480" not in (b480.stdout + b480.stderr) or "Spacewar" not in (b480.stdout + b480.stderr):
                raise AssertionError(
                    f"release build with steam_app_id=480 was not refused: exit {b480.returncode}\n{b480.stdout}{b480.stderr}"
                )

            # Development build allows app id 480 and proceeds to SteamAPI_Init (which fails when Steam is absent).
            out_dev = os.path.join(tmp, "out-dev-480")
            bdev = run_cmd(
                [jage_bin, "build", proj_480, "--platform", platform_name, "--runtime", rt, "--out", out_dev, "--development"],
                base_env,
                tmp,
            )
            if bdev.returncode != 0:
                raise AssertionError(f"development build with steam_app_id=480 failed ({bdev.returncode}): {bdev.stdout}{bdev.stderr}")
            exe_dev = find_executable(out_dev, exe_suffix)
            pdev = run_cmd([exe_dev, "--headless", "--batch-mode", "--frames", "1", "--fixed-hz", "60"], dict(base_env, SteamAppId="480"), tmp)
            if pdev.returncode != 3 or "Steam is absent" not in pdev.stderr or "SteamAPI_Init failed" not in pdev.stderr:
                raise AssertionError(
                    f"development player with SteamAppId=480 did not reach SteamAPI_Init: exit {pdev.returncode}\n{pdev.stdout}{pdev.stderr}"
                )

            # Matching live Steam app id passes the release gate; live 480 is refused even if env matched.
            env_ok = dict(base_env, SteamAppId="446170", JAGE_TEST_STEAM_STUB_MODE="ok:446170")
            pok = run_cmd([exe, "--headless", "--batch-mode", "--frames", "1", "--fixed-hz", "60"], env_ok, tmp)
            if pok.returncode != 0:
                raise AssertionError(f"release player with matching stub Steam app id failed: exit {pok.returncode}\n{pok.stdout}{pok.stderr}")

            # Started outside Steam: the player hands over before its first frame and ends with 0 and no error, whatever Steam's init would say.
            pout = run_cmd([exe, "--headless", "--batch-mode", "--frames", "1", "--fixed-hz", "60"], dict(base_env, JAGE_TEST_STEAM_STUB_MODE="outside"), tmp)
            if pout.returncode != 0 or "played 0 frames" not in pout.stdout or "Steam is absent" in pout.stderr:
                raise AssertionError(f"release player started outside Steam did not hand over: exit {pout.returncode}\n{pout.stdout}{pout.stderr}")

            env_live_480 = dict(base_env, SteamAppId="446170", JAGE_TEST_STEAM_STUB_MODE="ok:480")
            plive480 = run_cmd([exe, "--headless", "--batch-mode", "--frames", "1", "--fixed-hz", "60"], env_live_480, tmp)
            if plive480.returncode != 3 or "SteamAppId=480" not in plive480.stderr:
                raise AssertionError(
                    f"release player did not refuse live GetAppID()==480: exit {plive480.returncode}\n{plive480.stdout}{plive480.stderr}"
                )


def main() -> int:
    if len(sys.argv) not in (7, 8):
        print(f"usage: {sys.argv[0]} <jage> <runtime_dir> <platform> <rid> <exe_suffix> <steam_stub> [case]", file=sys.stderr)
        return 2
    only_case = sys.argv[7] if len(sys.argv) == 8 else None
    run_refusal_cases(
        os.path.abspath(sys.argv[1]),
        os.path.abspath(sys.argv[2]),
        sys.argv[3],
        sys.argv[4],
        sys.argv[5],
        os.path.abspath(sys.argv[6]),
        only_case,
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
