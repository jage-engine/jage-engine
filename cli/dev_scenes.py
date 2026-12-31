"""Check which program owns acceptance scenes."""
from pathlib import Path
import subprocess
import sys


def help_text(program, *command):
    return subprocess.check_output([program, "help", *command], text=True)


def check(root, programs):
    problems = []
    for folder in ("src", "include"):
        for path in (root / "engine").glob(f"*/{folder}/**/*_scene.*"):
            problems.append(f"scene outside tests: {path.relative_to(root)}")
    if (root / "engine/vfx/include/jage/vfx/scene.hpp").exists():
        problems.append("VFX test scene in public headers")
    for path in (root / "engine/audio/src").glob("*.cpp"):
        if "room_grid(" in path.read_text(encoding="utf-8") or "run_environment_bench(" in path.read_text(encoding="utf-8"):
            problems.append(f"audio fixture outside tests: {path.relative_to(root)}")
    water = root / "engine/water"
    for path in (water / "data", water / "src/scenes.cpp", water / "src/world_stage.cpp",
                 water / "src/coast.hpp", *(water / "src").glob("*_capture.cpp")):
        if path.exists():
            problems.append(f"water fixture outside tests: {path.relative_to(root)}")
    if programs:
        public, developer = programs
        for program, accepts in ((public, False), (developer, True)):
            names = {line.split()[0] for line in help_text(program).splitlines() if line.startswith("  ") and line.strip()}
            for name in ("aa", "ao", "clipmap", "contact-shadows", "exposure", "fog-lights", "gi",
                         "lights", "local-shadows", "penumbra", "reflections",
                         "shadow", "specular-aa"):
                if (name in names) != accepts:
                    problems.append(f"{program}: wrong ownership of {name}")
            for name in ("render", "test-scene", "play", "bench", "camera", "probe", "occlusion",
                         "quality", "skin", "impostor", "hlod", "material", "texture", "material-draw", "texture-draw"):
                if name not in names:
                    problems.append(f"{program}: missing {name}")
        for command, keep, remove in (("render", "bind-assets", "stencil-queue"),
                                      ("play", "--scene", "--test-scene"), ("quality", "report", "matrix"),
                                      ("vegetation", "bench <project> <world>", "--occlusion"),
                                      ("audio", "environment <project>", "--rooms"), ("audio", "bench --effect", "--environment"),
                                      ("vfx", "bench --graph", "scene ["), ("vfx", "measure", "--water"),
                                      ("ocean", "divergence", "canal-city"), ("play", "--scene", "--world-stage"), ("skin", "profile", "silhouette"),
                                      ("impostor", "inspect", "test-tree"), ("hlod", "bake", "scene ["), ("occlusion", "check", "bench")):
            usage = help_text(public, command)
            if remove not in help_text(developer, command):
                problems.append(f"{developer}: missing {command} {remove}")
            if keep not in usage or remove in usage:
                problems.append(f"{public}: wrong usage for {command}")
        ocean = help_text(developer, "ocean")
        for name in ("--scene", "--weather", "--surf-lake", "--camera", "--posts", "--drop", "--volumes"):
            if name not in ocean:
                problems.append(f"{developer}: missing ocean {name}")
        for command in (("audio", "bench", "--rooms", "2"), ("vfx", "scene"), ("vfx", "bench"), ("vfx", "decals"), ("vegetation", "render"), ("vegetation", "bench"),
                        ("ocean", "scene", "--scene", "coast", "--steps", "2"), ("ao", "room"), ("reflections", "room")):
            if subprocess.run([public, *command], capture_output=True).returncode != 2:
                problems.append(f"{public}: should refuse {' '.join(command)}")
    if problems:
        sys.exit("\n".join(problems))
    print("Acceptance scenes belong to the tests and the developer program.")


if __name__ == "__main__":
    check(Path(__file__).resolve().parents[1], sys.argv[1:])
