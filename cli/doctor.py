"""cli.doctor: jage doctor names what fails with its fix, one failing fixture per check (manual 01, "jage doctor").

Usage: doctor.py fixtures <jage>, the ctest cli.doctor against a build tree's jage: every check jage doctor --list-checks names has a fixture here,
or its failing fixture is a unit fixture of build.doctor (graphics, disk, paths: a missing GPU, a full volume and a path past 260 are no state a test makes).
doctor.py timing <cmake> <build dir> <config>, the ctest cli.doctor_timing (RUN_SERIAL): the build installed, packed and installed as an engine
package into a temporary home, then jage doctor --offline of that engine within 2 s, judged by the timing rule (a miss waits
for a calm machine with jage timing-calm and measures once more, two misses fail; JAGE_TIMING_ASSERT=0 reports only)."""
import json
import os
import pathlib
import shutil
import stat
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

UNIT_FIXTURES = {"graphics": "build.doctor graphics_disk_and_paths_report_each_failure_with_its_fix",
                 "disk": "build.doctor graphics_disk_and_paths_report_each_failure_with_its_fix",
                 "paths": "build.doctor graphics_disk_and_paths_report_each_failure_with_its_fix",
                 "cache": "assets.cache_use the_doctor_names_a_set_over_the_bound"}
if sys.platform.startswith("linux"):  # a desktop with each chooser and with none
    UNIT_FIXTURES["dialogs"] = "platform.virtual_x11_portal the_desktop_portal_is_asked_first_and_doctor_names_who_asks"
TOKEN = "c" * 64
TIMING_LIMIT_S = 2.0
failures = []


def host():
    return "windows" if sys.platform == "win32" else "macos" if sys.platform == "darwin" else "linux"


def run(jage, args, env, text=False):
    p = subprocess.run([jage, "doctor", *args] + ([] if text else ["--json"]), capture_output=True, text=True, encoding="utf-8", errors="replace", env=env, timeout=300)
    if TOKEN in p.stdout or TOKEN in p.stderr:
        failures.append(f"jage doctor {' '.join(args)} printed the feed token")
    if text:
        return p
    if p.returncode != 0:
        failures.append(f"jage doctor {' '.join(args)} --json exits {p.returncode}: {p.stdout[-400:]}{p.stderr[-400:]}")
        return []
    return json.loads(p.stdout)["findings"]


def expect(name, found, fid, severities, fix_part):
    """The fixture `name` makes the finding `fid` one of `severities` with `fix_part` in its fix."""
    f = next((x for x in found if x["id"] == fid), None)
    if f is None:
        failures.append(f"{name}: no finding {fid} among {[x['id'] for x in found]}")
    elif f["severity"] not in severities or fix_part not in f["fix"]:
        failures.append(f"{name}: {fid} is {f['severity']} with the fix {f['fix']!r}, the fixture wants {'/'.join(severities)} with {fix_part!r}")
    else:
        print(f"cli.doctor: {name}: {fid} {f['severity']}: {f['summary']} (fix: {f['fix']})")


def access_file(path, expires):
    path.write_text(json.dumps({"format": "jage-feed-access", "version": 1, "feed": "https://feed.example.com", "token": TOKEN, "pin": "",
                                "account": "acme", "expires": expires}) + "\n", encoding="utf-8")
    if sys.platform != "win32":
        os.chmod(path, stat.S_IRUSR | stat.S_IWUSR)


def fixtures(jage):
    with temp_dir("cli-doctor") as work:
        base = dict(os.environ, JAGE_BATCH="1", JAGE_EXPORT_HOME=str(work / "home"), JAGE_PACKAGES_DIR=str(work / "store"), JAGE_USER_CACHE_DIR=str(work / "cache"), JAGE_USER_DATA_DIR=str(work / "data"))
        base.pop("JAGE_DOTNET_ROOT", None)
        own = ["--platform", host()]
        covered = {}

        # install: another jage first on PATH
        stub = work / "other-engine"
        stub.mkdir()
        (stub / ("jage.exe" if sys.platform == "win32" else "jage")).write_text("a stand-in of another engine\n", encoding="utf-8")
        env = dict(base, PATH=str(stub) + os.pathsep + base.get("PATH", ""))
        found = run(jage, ["--offline", *own], env)
        covered["install"] = found
        expect("install", found, "install.path", ["warning"], "first on PATH")
        if host() == "linux":
            # install: https needs the system's OpenSSL 3 and its authorities; each one missing names its package
            expect("install", found, "install.downloads", ["ok"], "")
            broken = work / "no-openssl"
            broken.mkdir()
            (broken / "libssl.so.3").write_text("no library\n", encoding="utf-8")
            expect("install", run(jage, ["--offline", *own], dict(base, LD_LIBRARY_PATH=str(broken))), "install.downloads", ["warning"], "install the package libssl3")
            bare = dict(base, SSL_CERT_FILE=str(broken / "none.pem"), SSL_CERT_DIR=str(broken))
            expect("install", run(jage, ["--offline", *own], bare), "install.downloads", ["warning"], "install the package ca-certificates")

        # exports: no feed configured, read without --offline
        found = run(jage, own, base)
        covered["exports"] = found
        expect("exports", found, "exports.feeds", ["warning"], "jage export feeds add")

        # dotnet: JAGE_DOTNET_ROOT names a folder without the pinned SDK
        empty = work / "no-dotnet"
        empty.mkdir()
        found = run(jage, ["--offline", *own], dict(base, JAGE_DOTNET_ROOT=str(empty)))
        covered["dotnet"] = found
        sdk = next((x for x in found if x["id"] == "dotnet.sdk"), None)
        if sdk is not None and sdk["summary"] == "this engine was built without C#":
            print("cli.doctor: dotnet: this engine was built without C#, so no SDK is missing")
        else:
            expect("dotnet", found, "dotnet.sdk", ["error"], "JAGE_DOTNET_ROOT")

        # platform: a platform no exporter builds, named
        found = run(jage, ["--offline", "--platform", "no-such-platform"], base)
        covered["platform"] = found
        expect("platform", found, "platform.no-such-platform.exporter", ["error"], "jage export available")

        # project: a folder without project.json, also in the text form: exit 1 and the fix below the error
        folder = work / "not-a-project"
        folder.mkdir()
        found = run(jage, ["--offline", *own, "--project", str(folder)], base)
        covered["project"] = found
        expect("project", found, "project.file", ["error"], "jage new")
        p = run(jage, ["--offline", *own, "--project", str(folder)], base, text=True)
        if p.returncode != 1 or "error   project.file: no project.json in" not in p.stdout or "fix: name a project folder" not in p.stdout:
            failures.append(f"project: the text form exits {p.returncode}, a failed check exits 1 with its fix below it: {p.stdout[-600:]}")

        # project.engine: a project pinned to another engine version fails doctor, then passes after updating its pin
        pinned_proj = work / "pinned-project"
        made = subprocess.run([jage, "new", "PinDoc", "--folder", str(pinned_proj), "--template", "empty"],
                              capture_output=True, text=True, encoding="utf-8", errors="replace", env=base, timeout=120)
        if made.returncode != 0:
            failures.append(f"project.engine: jage new exits {made.returncode}: {made.stdout[-300:]}")
        else:
            pj_file = pinned_proj / "project.json"
            pj_data = json.loads(pj_file.read_text(encoding="utf-8"))
            pj_data.setdefault("settings", {})["editor_extensions"] = [{"name": "garden", "version": "1.0.0", "purpose": "Plant beds"}]
            pj_file.write_text(json.dumps(pj_data), encoding="utf-8")
            needed = run(jage, ["--offline", *own, "--project", str(pinned_proj)], base)
            expect("project.extensions", needed, "project.extensions", ["error"], "jage edit extension.install name=garden version=1.0.0")
            del pj_data["settings"]["editor_extensions"]
            pj_data["engine"] = {"version": "0.1.0-dev", "commit": "111122223333", "revision": 1}
            pj_file.write_text(json.dumps(pj_data, indent=2) + "\n", encoding="utf-8")
            found_pin = run(jage, ["--offline", *own, "--project", str(pinned_proj)], base)
            expect("project.engine", found_pin, "project.engine", ["error"], "jage engine install --commit 111122223333")
            upd = subprocess.run([jage, "project", "update", "--project", str(pinned_proj), "--json"],
                                 capture_output=True, text=True, encoding="utf-8", errors="replace", env=base, timeout=120)
            if upd.returncode != 0:
                failures.append(f"project.engine: jage project update exits {upd.returncode}: {upd.stdout[-300:]}")
            else:
                after_pin = run(jage, ["--offline", *own, "--project", str(pinned_proj)], base)
                if any(f["id"] == "project.engine" and f["severity"] == "error" for f in after_pin):
                    failures.append(f"project.engine: error remained after jage project update: {after_pin}")

        # signing: no user home for Android's debug key (the cache stays in the temporary folder); on a Mac an identity of a form
        # the signing component refuses, which needs no listing of the session's keychain
        env = {k: v for k, v in base.items() if k not in ("HOME", "USERPROFILE", "JAGE_ANDROID_DEBUG_KEYSTORE")}
        found = run(jage, ["--offline", "--platform", "android"], env)
        covered["signing"] = found
        expect("signing", found, "signing.android.identity", ["warning"], "Platform signatures")
        if host() == "macos":
            found = run(jage, ["--offline", "--platform", "macos"], dict(base, JAGE_APPLE_SIGN_IDENTITY="thumbprint:" + "0" * 40))
            expect("signing", found, "signing.macos.identity", ["error"], "JAGE_APPLE_SIGN_IDENTITY")

        # feed: an access file that expired after it was added
        access = work / "acme.jageaccess"
        access_file(access, 4102444800)
        added = subprocess.run([jage, "export", "feeds", "add", "acme", "--access-file", str(access)], capture_output=True, text=True, env=base, timeout=120)
        if added.returncode != 0:
            failures.append(f"feed: jage export feeds add exits {added.returncode}: {added.stdout[-400:]}")
        access_file(access, 1000)
        found = run(jage, ["--offline", *own], base)
        covered["feed"] = found
        expect("feed", found, "feed.acme.token", ["error"], "--access-file")

        # every registered check has its fixture here or a unit fixture
        listed = subprocess.run([jage, "doctor", "--list-checks"], capture_output=True, text=True, env=base, timeout=120)
        checks = [line.strip() for line in listed.stdout.splitlines() if line.strip()]
        if listed.returncode != 0 or not checks:
            failures.append(f"jage doctor --list-checks exits {listed.returncode} with {listed.stdout[-400:]!r}")
        for check in checks:
            if check in UNIT_FIXTURES:
                print(f"cli.doctor: {check}: its failing fixture is {UNIT_FIXTURES[check]}")
            elif check not in covered:
                failures.append(f"the registered check {check} has no failing fixture in cli/doctor.py and none in UNIT_FIXTURES")
        for check in list(covered) + list(UNIT_FIXTURES):
            if check not in checks:
                failures.append(f"cli/doctor.py has a fixture of {check}, which jage doctor --list-checks does not name")


def install_engine(cmake, build, config, work):
    """The build installed with cmake --install, packed by the installed jage and installed from that package into a home of the test's, as
    cli.first_game does (manual 01, "Engine packages"); the cmake --install folder removed. Returns the current engine's jage and the environment."""
    env = dict(os.environ, JAGE_BATCH="1", JAGE_EXPORT_HOME=str(work / "home"), JAGE_USER_CACHE_DIR=str(work / "cache"), JAGE_USER_DATA_DIR=str(work / "data"))
    for name in ("JAGE_DOTNET_ROOT", "DOTNET_ROOT", "JAGE_SHADER_LIBRARY", "JAGE_SHADER_DEPENDENCIES", "JAGE_FONT_LIBRARY", "JAGE_ROOT"):
        env.pop(name, None)
    exe = ".exe" if sys.platform == "win32" else ""
    steps = [[cmake, "--install", build, "--prefix", str(work / "engine")] + (["--config", config] if config else []),
             [str(work / "engine" / "bin" / ("jage" + exe)), "engine", "pack", "--out", str(work / "engine.jageexport"), "--json"],
             [str(work / "engine" / "bin" / ("jage" + exe)), "engine", "install", "--from", str(work / "engine.jageexport"), "--json"]]
    for step in steps:
        p = subprocess.run(step, capture_output=True, text=True, encoding="utf-8", errors="replace", env=env, timeout=1800)
        if p.returncode != 0:
            failures.append(f"timing: {' '.join(step[1:3])} exits {p.returncode}: {p.stdout[-400:]}{p.stderr[-400:]}")
            return None, env
    shutil.rmtree(work / "engine", ignore_errors=True)
    return str(work / "home" / "current" / "bin" / ("jage" + exe)), env


def timing(cmake, build, config):
    """jage doctor --offline of an installed engine within 2 s; the first start pages the binary in and is not measured."""
    with temp_dir("cli-doctor-timing") as work:
        jage, env = install_engine(cmake, build, config, work)
        if jage is not None:
            judge(jage, env)


def judge(jage, env):
    asserted = os.environ.get("JAGE_TIMING_ASSERT", "1") != "0"

    def measure():
        start = time.monotonic()
        p = subprocess.run([jage, "doctor", "--offline", "--json"], capture_output=True, text=True, env=env, timeout=300)
        seconds = time.monotonic() - start
        if p.returncode != 0:
            failures.append(f"timing: jage doctor --offline --json exits {p.returncode}: {p.stdout[-400:]}{p.stderr[-400:]}")
        return seconds

    def breakdown():
        """each check's wall time (jage doctor --times), printed beside a measurement over the bound"""
        p = subprocess.run([jage, "doctor", "--offline", "--times"], capture_output=True, text=True, env=env, timeout=300)
        for line in p.stdout.splitlines():
            if line.startswith("time "):
                print(f"timing cli.doctor_timing {line}")

    first = measure()
    seconds = measure()
    print(f"timing cli.doctor_timing jage doctor --offline: {seconds:.2f} s (bound {TIMING_LIMIT_S} s; the first start {first:.2f} s, not judged)")
    if seconds <= TIMING_LIMIT_S:
        print("timing cli.doctor_timing jage doctor --offline: held")
        return
    breakdown()
    if not asserted:
        print("timing cli.doctor_timing jage doctor --offline: over the bound, reported only (JAGE_TIMING_ASSERT=0)")
        return
    calm = subprocess.run([jage, "timing-calm"], capture_output=True, text=True, timeout=120)
    print(f"timing cli.doctor_timing jage doctor --offline: over the bound, {(calm.stdout + calm.stderr).strip()}, measuring again")
    again = measure()
    print(f"timing cli.doctor_timing jage doctor --offline: second measurement {again:.2f} s: {'held' if again <= TIMING_LIMIT_S else 'over the bound again'}")
    if again > TIMING_LIMIT_S:
        breakdown()
        failures.append(f"timing: jage doctor --offline took {seconds:.2f} s, then {again:.2f} s, over {TIMING_LIMIT_S} s twice")


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "fixtures":
        fixtures(os.path.abspath(sys.argv[2]))
    elif len(sys.argv) == 5 and sys.argv[1] == "timing":
        timing(sys.argv[2], sys.argv[3], sys.argv[4])
    else:
        sys.exit("usage: doctor.py fixtures <jage> | timing <cmake> <build dir> <config>")
    for f in failures:
        print(f"cli.doctor: {f}")
    print(f"cli.doctor: {sys.argv[1]}, {len(failures)} failures")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
