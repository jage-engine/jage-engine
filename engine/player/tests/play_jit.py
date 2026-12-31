"""An opt-in play learns once, replays its own methods, and ignores stale and damaged profiles.
The profile is per role folder: a host learns its own beside the client's, and one from before role folders moves with the cache and still prepares."""
import hashlib
import os
import pathlib
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

cli, project, assembly = sys.argv[1:]
with temp_dir("play-jit") as folder:
    root = pathlib.Path(folder).resolve()
    answers = root / "default.txt"
    cache = root / "cache"
    env = dict(os.environ, JAGE_TESTGAME_HOOK="world-default", HOME=str(root), APPDATA=str(root),
               XDG_DATA_HOME=str(root), JAGE_USER_CACHE_DIR=str(cache), JAGE_USER_DATA_DIR=str(root / "data"))

    def play(*options, role="client", environment=None):
        if answers.exists():
            answers.unlink()
        result = subprocess.run([cli, "play", project, "--assembly", assembly, "--headless", "--fixed-hz", "60",
                                 "--frames", "10", "--role", role, *options, "--", "--world-default", str(answers)],
                                env=environment or env, capture_output=True, text=True, timeout=60)
        assert result.returncode == 7, (result.returncode, result.stdout[-2000:], result.stderr[-2000:])
        logs = [log for log in root.rglob("player.log") if log.parent.name == role and cache not in log.parents]
        assert len(logs) == 1, logs
        return answers.read_bytes(), logs[0].read_text(encoding="utf-8")

    original, normal = play()
    assert "play JIT" not in normal and not list(cache.rglob("play-jit"))
    trained, cold = play("--prepare-jit")
    assert trained == original and re.search(r"play JIT saved [1-9]\d* methods", cold), cold[-2000:]
    files = list(cache.glob("*/client/play-jit/*.bin"))
    assert len(files) == 1, files
    profile = files[0]
    saved = profile.read_bytes()
    actual, warmed = play("--prepare-jit")
    assert actual == original and profile.read_bytes() == saved
    assert re.search(r"play JIT prepared ([1-9]\d*) of \1 methods", warmed), warmed[-2000:]
    assert "play JIT learning" not in warmed
    stale = bytearray(saved[:-32])
    stale[4] ^= 1
    for invalid in (saved[:12], stale + hashlib.sha256(stale).digest()):
        profile.write_bytes(invalid)
        actual, recovered = play("--prepare-jit")
        assert actual == original and "play JIT prepared" not in recovered
        assert "play JIT saved" in recovered and profile.read_bytes() != invalid, recovered[-2000:]
    kept = profile.read_bytes()
    hosted, host = play("--prepare-jit", role="host")
    host_files = list(cache.glob("*/host/play-jit/*.bin"))
    assert hosted == original and "play JIT prepared" not in host and re.search(r"play JIT saved [1-9]\d* methods", host), host[-2000:]
    assert len(host_files) == 1 and host_files[0].name == profile.name and profile.read_bytes() == kept, host_files
    # the client's profile where a cache from before role folders kept it
    old = root / "cache-before"
    (old / profile.parent.parent.parent.name / "play-jit").mkdir(parents=True)
    shutil.copyfile(profile, old / profile.parent.parent.parent.name / "play-jit" / profile.name)
    actual, moved = play("--prepare-jit", environment=dict(env, JAGE_USER_CACHE_DIR=str(old)))
    assert actual == original and re.search(r"play JIT prepared ([1-9]\d*) of \1 methods", moved), moved[-2000:]
    assert (old / profile.parent.parent.parent.name / "client" / "play-jit" / profile.name).exists()
    refused = subprocess.run([cli, "serve", project, "--prepare-jit", "--frames", "1"],
                             env=env, capture_output=True, text=True, timeout=30)
    assert refused.returncode == 2 and "--prepare-jit" in refused.stdout + refused.stderr, refused
    print("Default, learning, replay, damaged and stale profiles give identical game results; a host learned its own profile beside the client's,")
    print("and a profile from before role folders moved with the cache and prepared. Serve refused the play option.")
