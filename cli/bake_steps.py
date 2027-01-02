"""Bake the same files on every host and test failure before publication (manual 28)."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import time

source = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(source / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

jage, host, runtime = sys.argv[1:]
env = dict(os.environ, JAGE_BATCH="1")


def invoke(*args, refusal=""):
    result = subprocess.run([jage, *args], cwd=root, env=env, encoding="utf-8", errors="replace", capture_output=True, timeout=240)
    message = result.stdout + result.stderr
    if refusal:
        assert result.returncode and refusal in message, (args, refusal, message[-3200:])
        return message
    else:
        assert not result.returncode, (args, message[-3200:])
    return result.stdout


with temp_dir("bake-steps") as work:
    root = Path(work).resolve()
    game = root / "game"
    out = root / "out"
    invoke("new", "Garden", "--folder", game)
    (game / "editor").mkdir(exist_ok=True)
    bakers = game / "editor" / "Bakers.cs"
    shutil.copyfile(source / "tests/testgame/bake/Bakers.cs", bakers)
    plants = game / "plants.txt"
    plants.write_bytes(b"mint")
    (game / "a.txt").write_bytes(b"a")
    (game / "z.txt").write_bytes(b"z")
    settings = game / "project.json"

    def choose(*names):
        doc = json.loads(settings.read_text(encoding="utf-8"))
        doc["settings"]["build"]["bake_steps"] = ["garden." + name for name in names]
        settings.write_text(json.dumps(doc) + "\n", encoding="utf-8")

    choose("count", "seed")
    build = ["build", game, "--platform", host, "--server", "--out", out]
    verify = ["--trust-extensions", "--verify-bake"]
    invoke(*build, "--verify-bake", refusal="--trust-extensions")
    assert not list(game.rglob("Garden.Editor.dll")) and not out.exists()
    report = json.loads(invoke(*build, *verify, "--json"))
    assert "bake garden.count verified" in report["notes"] and "bake garden.seed verified" in report["notes"]
    assert not (game / "started").exists() and not list(out.rglob("*Editor.dll"))
    layout = next(out.rglob("manifest.json")).parent
    baked = layout / "baked"
    count = baked / "counts.bin"
    assert count.read_bytes() == struct.pack("<I", 4)
    assert (baked / "fruit/seed.bin").read_bytes() == struct.pack("<I", 524866043) + b"a"
    assert (baked / "empty").read_bytes() == b""
    manifest = layout / "manifest.json"
    first = manifest.read_bytes()
    cache = game / "cache/build/bake"
    commit = json.loads(invoke("contract", "--json"))["engine"]["commit"]
    prefix = hashlib.sha256((commit + "\n" + runtime).encode()).hexdigest()[:16] + "-"
    assert len(list(cache.glob(prefix + "*.bake"))) == 2
    choose("seed", "count")
    shutil.rmtree(cache)
    invoke(*build, *verify)
    assert manifest.read_bytes() == first
    hits = invoke(*build, "--trust-extensions")
    assert "bake garden.count cached" in hits and "bake garden.seed cached" in hits
    for entry in cache.glob("*.bake"):
        entry.write_bytes(b"damaged")
    assert "bake garden.count built" in invoke(*build, "--trust-extensions")
    plants.write_bytes(b"basil")
    changed = invoke(*build, "--trust-extensions")
    assert "bake garden.count built" in changed and "bake garden.seed cached" in changed
    assert count.read_bytes() == struct.pack("<I", 5)
    bakers.write_text(bakers.read_text(encoding="utf-8").replace("plants.Length", "plants.Length + 1"), encoding="utf-8")
    invoke(*build, "--trust-extensions")
    assert count.read_bytes() == struct.pack("<I", 6)
    before = manifest.read_bytes()
    kept = sorted(cache.iterdir())

    def unchanged():
        assert sorted(cache.iterdir()) == kept
        assert manifest.read_bytes() == before and count.read_bytes() == struct.pack("<I", 6)
        assert not (baked / "one").exists() and not (game / "started").exists()

    for name, why in [("read", "hidden.txt"), ("wrong", "Undeclared output 'wrong'"), ("fail", "The garden needs water"), ("missing", "did not write 'two'"),
                      ("iterator", "get_UtcNow"), ("async", "get_UtcNow"), ("virtual", "get_UtcNow"), ("null", "Bakers.Null: Inputs"),
                      ("clock", "get_UtcNow"), ("disk", "private.txt"), ("unknown", "No [BakeStep"), ("escape", "../outside"),
                      ("unstable", "different bytes"), ("conflict", "two bake outputs"), ("count", "distinct command names")]:
        choose("count", name)
        invoke(*build, *verify, refusal=why)
        unchanged()
    (game / "baked").mkdir()
    (game / "baked/counts.bin").write_bytes(b"old")
    choose("count")
    original = settings.read_bytes()
    doc = json.loads(original)
    doc["settings"]["build"]["loose"] = ["baked"]
    settings.write_text(json.dumps(doc), encoding="utf-8")
    invoke(*build, "--trust-extensions", refusal="reserved for bake steps")
    unchanged()
    settings.write_bytes(original)
    choose("slow")
    slow = json.loads(settings.read_text(encoding="utf-8"))
    limits = slow["settings"]["build"]["bake_timeouts"] = {"garden.slow": 1}
    settings.write_text(json.dumps(slow), encoding="utf-8")
    failure = invoke(*build, "--trust-extensions", refusal="garden.slow exceeded 1 s")
    assert "end-output" in failure and "begin-output" not in failure and len(failure) < 12000, failure[-500:]
    unchanged()
    limits["garden.slow"] = 10
    settings.write_text(json.dumps(slow), encoding="utf-8")
    assert "bake garden.slow built" in invoke(*build, "--trust-extensions")
    settings.write_bytes(original)
    invoke(*build, "--trust-extensions")
    kept = sorted(cache.iterdir())
    before = manifest.read_bytes()
    choose("cancel")
    with subprocess.Popen([jage, *build, *verify, "--progress"], cwd=root, env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, encoding="utf-8", errors="replace") as job:
        try:
            for line in job.stdout:
                if "Bake garden.cancel" in line:
                    time.sleep(1)
                    break
            else:
                raise AssertionError("no progress for the long bake step")
        finally:
            job.kill()
            job.wait(timeout=15)
    unchanged()
    choose("count")
    invoke(*build, refusal="--trust-extensions")
    invoke("edit", "build.run", "--project", game, "--no-extensions", "server=true", "verify_bake=true", "out=" + str(out), refusal="--trust-extensions")
    answer = invoke("edit", "build.run", "--project", game, "--trust-extensions", "server=true", "verify_bake=true", "out=" + str(out))
    assert "bake garden.count verified" in answer, answer[-1200:]
    request = dict(jsonrpc="2.0", id=1, method="tools/call",
                   params=dict(name="build.run", arguments=dict(server=True, verify_bake=True, out="builds/baked")))
    denied = subprocess.run([jage, "mcp", "--project", game], input=json.dumps(request) + "\n",
                            cwd=root, env=env, encoding="utf-8", capture_output=True, timeout=240)
    assert "--trust-extensions" in denied.stdout, denied.stdout
    call = subprocess.run([jage, "mcp", "--project", game, "--trust-extensions"], input=json.dumps(request) + "\n",
                          cwd=root, env=env, encoding="utf-8", capture_output=True, timeout=240)
    assert "bake garden.count verified" in call.stdout, (call.stdout[-1800:], call.stderr[-1200:])
    print("bake steps passed on", host)
