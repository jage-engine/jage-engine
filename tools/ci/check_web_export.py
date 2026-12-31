"""Package, install, build, verify and play the C++ test game on the CLI's isolated origin."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here))
from check_web_serve import check, serve  # noqa: E402
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402


def native_hash(jage, project, module, env):
    result = subprocess.run([jage, "play", project, "--module", module, "--headless", "--json", "--frames", "600", "--fixed-hz", "60"],
                            env=env, text=True, stdout=subprocess.PIPE, check=True)
    report = json.loads(result.stdout)
    counts = (report["frames"], report["steps"], report["entities"])
    value = report["world_hash"]
    if counts != (600, 600, 216) or not re.fullmatch(r"0x[0-9a-fA-F]{16}", value):
        raise RuntimeError(f"unexpected native frames, steps, entities or world hash: {counts}, {value}")
    return str(int(value, 16))


def run(host, web, work):
    jage = host / "cli/jage"
    module = host / ("scripting/libjage_testgame.dylib" if sys.platform == "darwin" else "scripting/libjage_testgame.so")
    project = work / "project"
    copy_project(here.parents[1] / "tests/testgame/project", project)
    out = work / "game"
    archive = work / "web.jageexport"
    env = dict(os.environ, JAGE_BATCH="1", JAGE_EXPORT_HOME=str(work / "installed"))

    def command(*args, refusal=None):
        result = subprocess.run([jage, *args], env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        print(result.stdout, flush=True)
        if args[0] == "build":
            for line in result.stdout.splitlines():
                if "the game asks for does not compile" in line:
                    raise RuntimeError(line)
        if refusal:
            if not result.returncode or refusal not in result.stdout:
                raise RuntimeError(f"expected a refusal naming {refusal}")
        else:
            result.check_returncode()

    command("export", "pack", "--runtime", web / "player/runtime", "--out", archive)
    command("export", "install", "--from", archive)
    build = ["build", project, "--platform", "web", "--out", out]
    simulation = sys.platform == "linux"
    if simulation:
        build.append("--development")
    command(*build, "--module", module, refusal="JAGE_WEB_GAME")
    command(*build, refusal="--census-module")
    command(*build, "--census-module", module)
    command("verify", out)
    manifest = json.loads((out / "manifest.json").read_bytes())
    if manifest["identity"]["platform"] != "web" or manifest["player"]["family"] != "web":
        raise RuntimeError("wrong identity or player family")
    files = {f["path"] for f in manifest["files"]}
    required = {"index.html", "jage-embed.mjs", "jage-player.js", "jage-player.wasm", "hosting.txt", "player.json",
                "packs/jage.shaders.jagepack", "packs/jage.shaders-gles.jagepack"}
    if required - files or any(path.endswith((".so", ".dll", ".dylib")) for path in files):
        raise RuntimeError(f"wrong web layout, missing {required - files} or shipped a host library")
    node = Path(os.environ["JAGE_EMSCRIPTEN"]) / "node/bin/node"
    subprocess.run([node, here.parents[1] / "engine/player/tests/web_paths.mjs", out, here.parents[1], host, web, work, os.environ["JAGE_EMSCRIPTEN"]], check=True)
    if simulation:
        native = work / "native"
        copy_project(here.parents[1] / "tests/testgame/project", native)
        expected = native_hash(jage, native, module, env)
        print(f"native world hash: {expected}", flush=True)
    with serve(jage, out) as port:
        check(port, "/", 200, (out / "index.html").read_bytes(), "text/html")
        check(port, "/jage-player.wasm", 200, mime="application/wasm", method="HEAD")
        origin = f"http://127.0.0.1:{port}/"
        subprocess.run([node, here / "web_run.mjs", "--export", origin], check=True)
        if simulation:
            subprocess.run([node, here / "web_run.mjs", "--export", origin + "?headless", "--expected-hash", expected], check=True)


if __name__ == "__main__":
    with temp_dir("web-export") as scratch:
        run(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(scratch))
