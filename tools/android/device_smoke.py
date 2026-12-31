#!/usr/bin/env python3
"""Installs a built APK on ONE device, starts it with arguments and prints what its log says (manual 28, "Android").

device_smoke.py --serial <serial> --apk <file> [--package <name>] [--abi arm64-v8a|armeabi-v7a] [--device-class <class>] [--test-mode] [--timeout <s>] [--marker <text>] [--expect <text>]... [--log <file>] [--adb <adb>] [-- <player arguments>]
device_smoke.py --serial <serial> --apk <file> --sleep-wake [--ready <text>] [--sleep-seconds <s>] [--settle-seconds <s>] [--pictures <folder>] [-- <player arguments>]
device_smoke.py --serial <serial> --apk <file> [--start-budget <mark>=<ms>]... [--memory-budget] [--starts <n>] [--settle-seconds <s>] [-- <player arguments>]

The device is named by --serial and by nothing else: without it the script refuses, and it never lists or picks a device.
It installs the APK (adb install -r -t [--abi <abi>]: a development build can be test-only), clears the log, starts the activity with the player arguments as the intent's string
array "jage.args" (--device-class prepends the player's --device-class <class>, which takes that graphics class alone, a GL class on a Vulkan device
among them, manual 08 "Selection at start"; --test-mode prepends --determinism-probe to run the physics, sim, ecs, geo and vfx determinism groups on the device), collects the log of the tag "jage" until the marker (the platform layer's "jage_android_main returned")
or the timeout, and prints the platform report, every error, every message of the Vulkan validation layer, the player's result, determinism and validation lines and the exit line. Exit code: the player's code
after the marker, 2 for a refused call, 3 when the marker did not come within the timeout, 4 when the player ended with 0 but no line of the tag up to the
marker holds the text of an --expect (each --expect is one text; a report line that runs only in some APKs, such as "java: project types ok", is required this way).
--sleep-wake is the screen step instead of the wait for the marker: it switches the screen off (KEYCODE_SLEEP), starts the activity behind the
lock screen, switches the screen on (KEYCODE_WAKEUP, wm dismiss-keyguard, which a secure lock refuses), waits for --ready in the log (the player's
"startup: first_game_frame") and reads the picture; then screen off and on once more with the app in front and the picture again, and it stops the
package. A picture is the app's when the focused window is the package's and no single colour covers 99.5 % of the screen (a black or cleared
frame); exit code 5 when one is not, 3 when --ready did not come. --pictures keeps both as PNG files.
--start-budget and --memory-budget are the budget run instead of the wait for the marker: --starts starts (3 unless given) of the activity,
each until the player's "startup: play_started" (with --memory-budget its "memory in play" line, which comes when the pipeline list replayed
beside play has ended: within a second of play_started, and after a minute and more of the driver's compiling at the first start after an
install, so that run takes a --timeout of 240; a key every 20 s keeps the screen on meanwhile). Before each start the package is
stopped, the screen woken, a key sent for the screen's timer and --settle-seconds waited (6 for this run unless given): a start within a
second of a wake-up is several times slower before the engine runs. A --start-budget names a startup mark and the milliseconds after the
process start its median over the starts may take (first_frame_presented=750), or "displayed", the TotalTime of am start -W, which is the
system's Displayed time from the intent. --memory-budget reads, after the last start and --settle-seconds, the player's line (what the engine owns against the budget of its tier and size, and the footprint
budget) and the package's TOTAL PSS of dumpsys meminfo, and compares the PSS with the footprint budget. Exit code 6 when a budget is passed,
3 when a start did not reach play. The package is stopped at the end.
--self-test runs the argument handling and the refusal paths against a stand-in adb; no device and no adb server are touched.
"""
import argparse
import collections
import filecmp
import glob
import os
import queue
import re
import shlex
import statistics
import struct
import subprocess
import sys
import threading
import time
import zlib

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "ci"))
from test_temp import temp_dir  # noqa: E402

ACTIVITY = "io.jage.shell.JageActivity"
TAG = "jage"
MARKER = "jage_android_main returned"
READY = "startup: first_game_frame"
FLAT_SHARE = 0.995


class Refused(Exception):
    pass


def shell_quote(text):
    return "'" + text.replace("'", "'\\''") + "'"


def intent_arguments(args):
    """The player arguments as am's --esa value: one string array, a comma inside an argument escaped as am's help says."""
    return ",".join(a.replace(",", "\\,") for a in args)


def am_split(value):
    """What am start makes of an --esa value: split at a comma without a backslash before it, the backslash kept, trailing empty items dropped
    (Intent.parseCommandArgs: value.split("(?<!\\\\),"))."""
    items = re.split(r"(?<!\\),", value)
    while items and items[-1] == "":
        items.pop()
    return items


def arrived(args):
    """The words the player sees: am's array with the platform entry's "\\," to "," in each word (android::command_line)."""
    return [item.replace("\\,", ",") for item in am_split(intent_arguments(args))]


def start_command(package, args, wait=True):
    command = ["am", "start", "-S"] + (["-W"] if wait else []) + ["-n", package + "/" + ACTIVITY]
    if args:
        command += ["--esa", "jage.args", intent_arguments(args)]
    return " ".join(shell_quote(c) for c in command)


def find_aapt2():
    home = os.environ.get("ANDROID_HOME", "")
    tools = sorted(glob.glob(os.path.join(home, "build-tools", "*", "aapt2"))) if home else []
    return tools[-1] if tools else ""


def parse(argv):
    player_args = []
    if "--" in argv:
        cut = argv.index("--")
        argv, player_args = argv[:cut], argv[cut + 1:]
    p = argparse.ArgumentParser(prog="device_smoke.py", add_help=True)
    p.add_argument("--serial", default=None)
    p.add_argument("--apk", default=None)
    p.add_argument("--package", default=None)
    p.add_argument("--abi", default=None)
    p.add_argument("--test-mode", action="store_true")
    p.add_argument("--timeout", type=float, default=120.0)
    p.add_argument("--marker", default=MARKER)
    p.add_argument("--expect", action="append", default=[])
    p.add_argument("--log", default=None)
    p.add_argument("--adb", default=None)
    p.add_argument("--self-test", action="store_true")
    p.add_argument("--sleep-wake", action="store_true")
    p.add_argument("--ready", default=READY)
    p.add_argument("--sleep-seconds", type=float, default=5.0)
    p.add_argument("--settle-seconds", type=float, default=None)
    p.add_argument("--pictures", default=None)
    p.add_argument("--start-budget", action="append", default=[])
    p.add_argument("--memory-budget", action="store_true")
    p.add_argument("--starts", type=int, default=3)
    p.add_argument("--device-class", default=None)
    o = p.parse_args(argv)
    if o.test_mode and "--determinism-probe" not in player_args:
        player_args = ["--determinism-probe"] + player_args
    if o.device_class is not None and "--device-class" not in player_args:
        player_args = ["--device-class", o.device_class] + player_args
    o.player_args = player_args
    return o


def check(o, adb):
    if o.serial is None:
        raise Refused("--serial is missing: name the one device to use; this script never picks one")
    if not o.serial.strip() or any(c.isspace() for c in o.serial):
        raise Refused("--serial '" + o.serial + "' is no device serial")
    if o.apk is None or not os.path.isfile(o.apk):
        raise Refused("--apk names no file" + ("" if o.apk is None else ": " + o.apk))
    if o.abi is not None and o.abi not in ("arm64-v8a", "armeabi-v7a"):
        raise Refused("--abi is arm64-v8a or armeabi-v7a, not '" + o.abi + "'")
    if o.device_class is not None and o.device_class not in ("vk13-heap", "vk13-bounded", "vk11", "gl32", "gl31", "gl30"):
        raise Refused("--device-class is vk13-heap, vk13-bounded, vk11, gl32, gl31 or gl30, not '" + o.device_class + "'")
    if o.timeout <= 0:
        raise Refused("--timeout takes seconds above 0")
    if o.settle_seconds is None:
        o.settle_seconds = 6.0 if (o.start_budget or o.memory_budget) else 2.0
    if o.sleep_seconds < 0 or o.settle_seconds < 0:
        raise Refused("--sleep-seconds and --settle-seconds take seconds of 0 or more")
    if o.pictures is not None and not os.path.isdir(o.pictures):
        raise Refused("--pictures names no folder: " + o.pictures)
    o.start_budgets = []
    for b in o.start_budget:
        name, sep, ms = b.partition("=")
        if not sep or not re.fullmatch(r"[a-z_]+", name) or not re.fullmatch(r"[0-9]+(\.[0-9]+)?", ms) or float(ms) <= 0:
            raise Refused("--start-budget takes <startup mark>=<milliseconds above 0>, not '" + b + "'")
        o.start_budgets.append((name, float(ms)))
    o.budgets = bool(o.start_budgets) or o.memory_budget
    if o.budgets and o.sleep_wake:
        raise Refused("--sleep-wake and the budget run are two runs: give one of them")
    if o.starts < 1:
        raise Refused("--starts takes a count of 1 or more")
    for a in o.player_args:
        if a.endswith("\\"):
            raise Refused("the player argument '" + a + "' ends with a backslash, which am would read as escaping the comma after it")
    if not adb:
        raise Refused("no adb: pass --adb or set ANDROID_HOME to the SDK with platform-tools")


def run(adb, serial, args, check_rc=True):
    r = subprocess.run(adb + ["-s", serial] + args, capture_output=True, text=True)
    if check_rc and r.returncode != 0:
        raise Refused("adb -s " + serial + " " + " ".join(args) + " failed (" + str(r.returncode) + "): " + (r.stdout + r.stderr).strip())
    return r.stdout


def package_of(o):
    if o.package:
        return o.package
    aapt2 = find_aapt2()
    if not aapt2:
        raise Refused("no --package and no aapt2 under ANDROID_HOME/build-tools to read it from the APK")
    r = subprocess.run([aapt2, "dump", "packagename", o.apk], capture_output=True, text=True)
    name = r.stdout.strip()
    if r.returncode != 0 or not name:
        raise Refused("aapt2 names no package for " + o.apk + ": " + r.stderr.strip())
    return name


def collect(adb, serial, marker, timeout, log_file, awake=False):
    """The tag's lines from the moment of the call until the marker or the timeout; (lines, seen). awake: a key every 20 s, which keeps the screen on."""
    proc = subprocess.Popen(adb + ["-s", serial, "logcat", "-v", "tag", TAG + ":V", "*:S"], stdout=subprocess.PIPE, text=True)
    lines = queue.Queue()

    def reader():
        for line in proc.stdout:
            lines.put(line.rstrip("\n"))
        lines.put(None)

    try:
        threading.Thread(target=reader, daemon=True).start()
        got, seen, deadline = [], False, time.monotonic() + timeout
        key_at = time.monotonic() + 20.0
        while not seen:
            left = deadline - time.monotonic()
            if left <= 0:
                break
            if awake and time.monotonic() >= key_at:
                run(adb, serial, ["shell", "input", "keyevent", "KEYCODE_SHIFT_LEFT"])
                key_at = time.monotonic() + 20.0
            try:
                line = lines.get(timeout=min(left, 1.0))
            except queue.Empty:
                continue
            if line is None:
                break
            got.append(line)
            if log_file is not None:
                log_file.write(line + "\n")
            seen = marker in line
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    return got, seen


def picture(adb, serial):
    """The screen as screencap's raw RGBA: width, height, the pixels and the most frequent colour of every 16th pixel with its share."""
    r = subprocess.run(adb + ["-s", serial, "exec-out", "screencap"], capture_output=True)
    data = r.stdout
    width, height = struct.unpack_from("<II", data, 0) if len(data) >= 8 else (0, 0)
    head = len(data) - width * height * 4
    if r.returncode != 0 or width == 0 or height == 0 or head not in (12, 16):
        raise Refused("adb -s " + serial + " exec-out screencap gave no picture (" + str(len(data)) + " bytes)")
    pixels = data[head:]
    colour, count = collections.Counter(zip(pixels[0::64], pixels[1::64], pixels[2::64])).most_common(1)[0]
    return width, height, pixels, colour, count / len(pixels[0::64])


def write_png(path, width, height, pixels):
    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))
    rows = b"".join(b"\0" + pixels[y * width * 4:(y + 1) * width * 4] for y in range(height))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(rows, 1)) + chunk(b"IEND", b""))


def app_picture(adb, o, package, number, what):
    """One line on what the screen shows; (line, ok)."""
    focus = [l.strip() for l in run(adb, o.serial, ["shell", "dumpsys", "window"], check_rc=False).splitlines() if "mCurrentFocus" in l]
    width, height, pixels, colour, share = picture(adb, o.serial)
    if o.pictures is not None:
        write_png(os.path.join(o.pictures, str(number) + "-" + what.replace(" ", "-").replace(",", "") + ".png"), width, height, pixels)
    text = what + ": " + str(width) + "x" + str(height) + ", " + ("%.1f" % (100.0 * share)) + " %% of it the colour #%02x%02x%02x" % colour
    if not any(package + "/" in l for l in focus):
        return text + "; FAILED: the app's window is not the focused one (" + ("; ".join(focus) or "no mCurrentFocus") + ")", False
    if share >= FLAT_SHARE:
        return text + "; FAILED: nothing of the app is drawn", False
    return text + "; the app's picture", True


def sleep_wake(adb, o, package, log_file):
    """The screen step; (the tag's lines, None when --ready did not come, else the picture lines with their verdicts)."""
    def key(name):
        run(adb, o.serial, ["shell", "input", "keyevent", name])

    def screen_on():
        key("KEYCODE_WAKEUP")
        run(adb, o.serial, ["shell", "wm", "dismiss-keyguard"])

    key("KEYCODE_SLEEP")
    time.sleep(o.settle_seconds)
    print("starting " + package + "/" + ACTIVITY + " with the screen off" + (" with " + " ".join(o.player_args) if o.player_args else ""))
    run(adb, o.serial, ["shell", start_command(package, o.player_args, wait=False)])
    time.sleep(o.sleep_seconds)
    screen_on()
    lines, seen = collect(adb, o.serial, o.ready, o.timeout, log_file)
    if not seen:
        return lines, None
    time.sleep(o.settle_seconds)
    pictures = [app_picture(adb, o, package, 1, "started with the screen off, then on")]
    key("KEYCODE_SLEEP")
    time.sleep(o.sleep_seconds)
    screen_on()
    time.sleep(o.settle_seconds)
    pictures.append(app_picture(adb, o, package, 2, "screen off and on with the app in front"))
    run(adb, o.serial, ["shell", "am", "force-stop", package])
    return lines, pictures


def budget_run(adb, o, package, log_file):
    """The budget run; (the tag's lines of every start, None when a start did not reach play, else the result lines with their verdicts)."""
    wanted = "memory in play" if o.memory_budget else "startup: play_started"
    marks = {name: [] for name, _ in o.start_budgets}
    every, last = [], []
    for n in range(o.starts):
        # a start within a second of a wake-up is several times slower before the engine runs: awake, a key for the screen's timer, settled
        run(adb, o.serial, ["shell", "am", "force-stop", package])
        run(adb, o.serial, ["shell", "input", "keyevent", "KEYCODE_WAKEUP"])
        run(adb, o.serial, ["shell", "wm", "dismiss-keyguard"])
        run(adb, o.serial, ["shell", "input", "keyevent", "KEYCODE_SHIFT_LEFT"])
        time.sleep(o.settle_seconds)
        run(adb, o.serial, ["shell", "input", "keyevent", "KEYCODE_SHIFT_LEFT"])
        run(adb, o.serial, ["logcat", "-c"])
        print("start " + str(n + 1) + " of " + str(o.starts) + ": " + package + "/" + ACTIVITY + (" with " + " ".join(o.player_args) if o.player_args else ""))
        started = run(adb, o.serial, ["shell", start_command(package, o.player_args)])
        last, seen = collect(adb, o.serial, wanted, o.timeout, log_file, awake=True)
        every += last
        if not seen:
            return every, None
        for name in marks:
            found = [re.search(r"TotalTime: ([0-9]+)", started)] if name == "displayed" else [re.search(r"startup: " + name + r" at ([0-9.]+) ms", l) for l in last]
            marks[name] += [float(m.group(1)) for m in found if m][:1]
    results = []
    for name, budget in o.start_budgets:
        values = marks[name]
        if len(values) != o.starts:
            results.append(("start " + name + ": FAILED: " + str(o.starts - len(values)) + " of " + str(o.starts) + " starts logged no such mark", False))
            continue
        median = statistics.median(values)
        text = "start " + name + ": median " + ("%.0f" % median) + " ms (" + ", ".join("%.0f" % v for v in values) + "), budget " + ("%.0f" % budget) + " ms"
        results.append((text if median <= budget else text + "; FAILED: over the budget", median <= budget))
    if o.memory_budget:
        time.sleep(o.settle_seconds)
        line = next((l for l in reversed(last) if "memory in play" in l), "")
        m = re.search(r"engine-owned ([0-9.]+) MiB of budget ([0-9.]+) MiB.*footprint budget ([0-9.]+) MiB, (tier .*)$", line)
        info = run(adb, o.serial, ["shell", "dumpsys", "meminfo", package], check_rc=False)
        pss = re.search(r"TOTAL PSS:\s+([0-9]+)", info) or re.search(r"^\s*TOTAL\s+([0-9]+)", info, re.M)
        if not m or not pss:
            results.append(("memory: FAILED: " + ("the player's line does not read: " + line if not m else "dumpsys meminfo names no TOTAL PSS"), False))
        else:
            owned, budget, footprint, where = float(m.group(1)), float(m.group(2)), float(m.group(3)), m.group(4)
            mib = int(pss.group(1)) / 1024.0
            text = "memory: engine-owned " + ("%.1f" % owned) + " MiB of budget " + ("%.1f" % budget) + " MiB, " + where
            results.append((text if owned <= budget else text + "; FAILED: over the budget", owned <= budget))
            text = "memory: PSS " + ("%.1f" % mib) + " MiB of footprint budget " + ("%.1f" % footprint) + " MiB"
            results.append((text if mib <= footprint else text + "; FAILED: over the budget", mib <= footprint))
    run(adb, o.serial, ["shell", "am", "force-stop", package])
    return every, results


def message_of(line):
    """`-v tag` lines are 'I/jage    : <message>', the tag padded to eight characters."""
    head, sep, rest = line.partition(": ")
    return rest if sep and "/" in head else line


def main(argv, adb_default=None):
    o = parse(argv)
    if o.self_test:
        return self_test()
    adb = [o.adb] if o.adb else adb_default
    if adb is None:
        home = os.environ.get("ANDROID_HOME", "")
        path = os.path.join(home, "platform-tools", "adb") if home else ""
        adb = [path] if path and os.path.exists(path) else []
    try:
        only = os.environ.get("JAGE_TEST_ADB")
        if adb_default is None and adb and only is not None and not (os.path.isfile(only) and filecmp.cmp(adb[0], only, shallow=False)):
            raise Refused(adb[0] + " was not started: JAGE_TEST_ADB allows " + only + " and no other program to reach a device from a test")
        check(o, adb)
        env_serial = os.environ.pop("ANDROID_SERIAL", None)
        if env_serial is not None and env_serial != o.serial:
            print("ANDROID_SERIAL " + env_serial + " is ignored: the device is --serial " + o.serial)
        state = run(adb, o.serial, ["get-state"], check_rc=False).strip()
        if state != "device":
            raise Refused("the device " + o.serial + " is not ready (adb get-state: " + (state or "no answer") + ")")
        package = package_of(o)
        print("installing " + o.apk + " as " + package + " on " + o.serial)
        install_cmd = ["install", "-r", "-t"] + (["--abi", o.abi] if o.abi else []) + [o.apk]
        try:
            run(adb, o.serial, install_cmd)
        except Refused as e:
            if "INSTALL_FAILED_UPDATE_INCOMPATIBLE" in str(e):
                command = shlex.join(["adb", "-s", o.serial, "uninstall", package])
                raise Refused(str(e) + "\nThe installed package is signed with a different certificate. "
                              "Use its signing key, or remove the installed app and its data before retrying:\n" + command) from e
            raise
        run(adb, o.serial, ["logcat", "-c"])
        log_file = open(o.log, "w", encoding="utf-8") if o.log else None
        pictures = None
        try:
            if o.sleep_wake:
                lines, pictures = sleep_wake(adb, o, package, log_file)
                seen = pictures is not None
            elif o.budgets:
                lines, pictures = budget_run(adb, o, package, log_file)
                seen = pictures is not None
            else:
                print("starting " + package + "/" + ACTIVITY + (" with " + " ".join(o.player_args) if o.player_args else ""))
                run(adb, o.serial, ["shell", start_command(package, o.player_args)])
                lines, seen = collect(adb, o.serial, o.marker, o.timeout, log_file)
        finally:
            if log_file is not None:
                log_file.close()
    except Refused as e:
        print("refused: " + str(e))
        return 2
    messages = [message_of(l) for l in lines]
    for line, m in zip(lines, messages):
        if m.startswith(("platform: ", "platform report", "played ", "validation: ", "determinism: ")) or "vulkan validation: " in m or "determinism: " in m or MARKER in m or line[:2] in ("E/", "F/"):
            print(m)
    if not seen:
        wanted = o.ready if o.sleep_wake else ("memory in play" if o.memory_budget else "startup: play_started") if o.budgets else o.marker
        print("no '" + wanted + "' within " + str(o.timeout) + " s; " + str(len(lines)) + " lines of the tag " + TAG + " came")
        return 3
    if o.sleep_wake or o.budgets:
        for text, _ in pictures:
            print(text)
        return 0 if all(ok for _, ok in pictures) else 5 if o.sleep_wake else 6
    code = 0
    for m in messages:
        if MARKER in m:
            tail = m.split(MARKER, 1)[1].strip()
            code = int(tail) if tail.lstrip("-").isdigit() else 1
    missing = [e for e in o.expect if not any(e in m for m in messages)]
    for e in missing:
        print("expected but missing: " + e)
    return 4 if missing and code == 0 else code


# the stand-in adb of the self-test: it replays tools/android/adb_transcript.json, as the C++ tests' jage_standin_adb does
FAKE_ADB = r'''
import json, os, sys, time
args = sys.argv[1:]
with open(os.environ["JAGE_STANDIN_ADB_CALLS"], "a", encoding="utf-8") as f:
    f.write(" ".join(args) + "\n")
serial = ""
if args[:1] == ["-s"] and len(args) > 1:
    serial, args = args[1], args[2:]
with open(os.environ["JAGE_STANDIN_ADB_TRANSCRIPT"], encoding="utf-8") as f:
    scenarios = json.load(f)["scenarios"]


def answers(name):
    s = scenarios[name]
    return s.get("answers", []) + (answers(s["base"]) if s.get("base") else [])


def matches(a):
    want = a.get("args", [])
    if a.get("serial") and a["serial"] != serial or len(args) < len(want) or (len(args) > len(want) and not a.get("more")):
        return False
    return all(g == w or (w.endswith("*") and g.startswith(w[:-1])) for g, w in zip(args, want))


for a in answers(os.environ.get("JAGE_STANDIN_ADB_SCENARIO") or "smoke"):
    if matches(a):
        time.sleep(a.get("hang", 0))
        for part in a.get("bytes", []):
            sys.stdout.buffer.write(bytes.fromhex(part["hex"]) * part.get("repeat", 1))
        sys.stdout.buffer.flush()
        for line in a.get("stdout", []):
            print(line, flush=True)
        for line in a.get("stderr", []):
            print(line, file=sys.stderr, flush=True)
        sys.exit(a.get("exit", 0))
print("standin adb: the scenario " + (os.environ.get("JAGE_STANDIN_ADB_SCENARIO") or "smoke") + " answers no call " + " ".join(sys.argv[1:]), file=sys.stderr, flush=True)
sys.exit(9)
'''


def self_test():
    with temp_dir("device-smoke") as work:
        return self_test_in(str(work))


def self_test_in(work):
    import contextlib
    import io
    fake = os.path.join(work, "adb.py")
    with open(fake, "w") as f:
        f.write(FAKE_ADB)
    apk = os.path.join(work, "game.apk")
    with open(apk, "wb") as f:
        f.write(b"PK")
    calls = os.path.join(work, "calls.txt")
    os.environ["JAGE_STANDIN_ADB_CALLS"] = calls
    os.environ["JAGE_STANDIN_ADB_TRANSCRIPT"] = os.path.join(os.path.dirname(os.path.abspath(__file__)), "adb_transcript.json")
    adb = [sys.executable, "-X", "utf8", fake]
    failures = []

    def call(argv, expect_code, expect_text, env=None):
        if os.path.exists(calls):
            os.remove(calls)
        for k, v in (env or {}).items():
            os.environ[k] = v
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = main(argv, adb_default=adb)
        for k in (env or {}):
            del os.environ[k]
        text = out.getvalue()
        if code != expect_code or expect_text not in text:
            failures.append(" ".join(argv) + ": exit " + str(code) + ", wanted " + str(expect_code) + " with '" + expect_text + "'\n" + text)
        return text

    # refusals: no serial, an empty one, no APK, no adb; none of them calls adb
    call(["--apk", apk], 2, "refused: --serial is missing: name the one device to use; this script never picks one")
    call(["--serial", "", "--apk", apk], 2, "refused: --serial '' is no device serial")
    call(["--serial", "R5CX", "--apk", os.path.join(work, "missing.apk")], 2, "refused: --apk names no file")
    if os.path.exists(calls):
        failures.append("a refused call ran adb")
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        code = main(["--serial", "R5CX", "--apk", apk, "--package", "a.b"], adb_default=[])
    if code != 2 or "refused: no adb" not in out.getvalue():
        failures.append("a missing adb was not refused: " + out.getvalue())
    # under a test no adb of this machine is started, whoever names it
    out = io.StringIO()
    allowed = os.environ.get("JAGE_TEST_ADB")
    os.environ["JAGE_TEST_ADB"] = "none"
    with contextlib.redirect_stdout(out):
        code = main(["--serial", "R5CX", "--apk", apk, "--package", "a.b", "--adb", fake])
    os.environ.pop("JAGE_TEST_ADB")
    if allowed is not None:
        os.environ["JAGE_TEST_ADB"] = allowed
    if code != 2 or "JAGE_TEST_ADB allows none" not in out.getvalue() or os.path.exists(calls):
        failures.append("an adb the test does not allow was not refused: " + out.getvalue())
    # a device that is not ready is refused after get-state, before the install
    call(["--serial", "R5CX", "--apk", apk, "--package", "a.b"], 2, "is not ready (adb get-state: offline)", {"JAGE_STANDIN_ADB_SCENARIO": "offline"})
    with open(calls, encoding="utf-8") as f:
        if f.read().strip() != "-s R5CX get-state":
            failures.append("a device not ready went past get-state")
    text = call(["--serial", "R5CX", "--apk", apk, "--package", "a.b"], 2,
                "signed with a different certificate", {"JAGE_STANDIN_ADB_SCENARIO": "incompatible"})
    if "adb -s R5CX uninstall a.b" not in text or "app and its data" not in text:
        failures.append("the incompatible-install message lacks the manual uninstall command and its data loss: " + text)
    with open(calls, encoding="utf-8") as f:
        if f.read().splitlines() != ["-s R5CX get-state", "-s R5CX install -r -t " + apk]:
            failures.append("an incompatible install ran another adb command")
    # the whole run: install, clear, start with the arguments, the log until the marker, the report and the exit line
    text = call(["--serial", "R5CX", "--apk", apk, "--package", "com.jage_test_game.jage_test_game", "--timeout", "20", "--", "--platform-report", "exit", "a,b"], 0, "platform report, exit 0")
    with open(calls, encoding="utf-8") as f:
        seen = f.read().splitlines()
    want_start = "-s R5CX shell 'am' 'start' '-S' '-W' '-n' 'com.jage_test_game.jage_test_game/" + ACTIVITY + "' '--esa' 'jage.args' '--platform-report,exit,a\\,b'"
    if seen[:4] != ["-s R5CX get-state", "-s R5CX install -r -t " + apk, "-s R5CX logcat -c", want_start] or not seen[4].startswith("-s R5CX logcat -v tag jage:V"):
        failures.append("the adb calls were:\n" + "\n".join(seen))
    if any(not l.startswith("-s R5CX ") for l in seen):
        failures.append("an adb call without the serial: " + "\n".join(seen))
    for want in ["build: an error line", "platform: platform android", "platform: capability touch", "played 600 frames, exit 0", "rhi: vulkan validation: VUID-x: a warning",
                 "validation: the layer on 2 devices, 1 messages", "platform: jage_android_main returned 0"]:
        if want not in text:
            failures.append("the output lacks " + want + ":\n" + text)
    if "after the marker" in text:
        failures.append("lines after the marker were printed")
    # --expect: a text the log holds passes, one it lacks ends with 4 and names it
    call(["--serial", "R5CX", "--apk", apk, "--package", "a.b", "--expect", "played 600 frames", "--"], 0, "played 600 frames, exit 0")
    call(["--serial", "R5CX", "--apk", apk, "--package", "a.b", "--expect", "played 600", "--expect", "java: project types ok"], 4, "expected but missing: java: project types ok")
    # --abi and --test-mode: forwards --abi to adb install, prepends --determinism-probe and prints determinism lines; bad ABI refused
    call(["--serial", "R5CX", "--apk", apk, "--package", "a.b", "--abi", "x86"], 2, "refused: --abi is arm64-v8a or armeabi-v7a")
    # --device-class: a class by name reaches the player's arguments first; an unknown one is refused before adb
    call(["--serial", "R5CX", "--apk", apk, "--package", "a.b", "--device-class", "gles"], 2, "refused: --device-class is vk13-heap, vk13-bounded, vk11, gl32, gl31 or gl30, not 'gles'")
    call(["--serial", "R5CX", "--apk", apk, "--package", "a.b", "--device-class", "gl32", "--", "exit"], 0, "exit 0")
    with open(calls, encoding="utf-8") as f:
        started = [line for line in f.read().splitlines() if " 'am' 'start' " in line]
    if not started or not started[0].endswith("'--esa' 'jage.args' '--device-class,gl32,exit'"):
        failures.append("--device-class gl32 did not lead the intent's arguments: " + "\n".join(started))
    text = call(["--serial", "R5CX", "--apk", apk, "--package", "a.b", "--abi", "armeabi-v7a", "--test-mode"], 0, "determinism: physics hash 0x1234567890abcdef")
    with open(calls, encoding="utf-8") as f:
        seen = f.read().splitlines()
    if seen[1] != "-s R5CX install -r -t --abi armeabi-v7a " + apk or "'--determinism-probe'" not in seen[3]:
        failures.append("--abi / --test-mode adb calls were:\n" + "\n".join(seen))
    # no marker within the timeout
    call(["--serial", "R5CX", "--apk", apk, "--package", "a.b", "--timeout", "1"], 3, "no 'jage_android_main returned' within 1.0 s", {"JAGE_STANDIN_ADB_SCENARIO": "silent"})
    call(["--serial", "R5CX", "--apk", apk, "--package", "a.b", "--", "dir\\"], 2, "ends with a backslash")
    if intent_arguments(["x,y", "back\\slash"]) != "x\\,y,back\\slash" or shell_quote("it's") != "'it'\\''s'":
        failures.append("the quoting of arguments changed")
    # what arrives: am keeps the backslash of "\\," (round 3 on both phones: "--java-bounds names member without a number above 0"), the entry removes it
    words = ["--java-report", "exit", "--java-bounds", "member=150,named=100,resolution=2000", "--", "--java-smoke", "--java-bounds", "member=300", "a\\b"]
    if am_split(intent_arguments(words))[3] != "member=150\\,named=100\\,resolution=2000" or arrived(words) != words:
        failures.append("the words do not arrive whole: " + repr(am_split(intent_arguments(words))) + " " + repr(arrived(words)))
    # the screen step: screen off, the start without -W, screen on and the keyguard dismissed, the ready line, two pictures, the package stopped
    quick = ["--serial", "R5CX", "--apk", apk, "--package", "a.b", "--sleep-wake", "--sleep-seconds", "0", "--settle-seconds", "0", "--timeout", "20"]
    text = call(quick + ["--pictures", work], 0, "screen off and on with the app in front: 64x32, 50.0 % of it the colour #000000; the app's picture")
    with open(calls, encoding="utf-8") as f:
        seen = f.read().splitlines()
    on = ["-s R5CX shell input keyevent KEYCODE_WAKEUP", "-s R5CX shell wm dismiss-keyguard"]
    shot = ["-s R5CX shell dumpsys window", "-s R5CX exec-out screencap"]
    want = (["-s R5CX get-state", "-s R5CX install -r -t " + apk, "-s R5CX logcat -c", "-s R5CX shell input keyevent KEYCODE_SLEEP",
             "-s R5CX shell 'am' 'start' '-S' '-n' 'a.b/" + ACTIVITY + "'"] + on + ["-s R5CX logcat -v tag jage:V *:S"] + shot
            + ["-s R5CX shell input keyevent KEYCODE_SLEEP"] + on + shot + ["-s R5CX shell am force-stop a.b"])
    if seen != want:
        failures.append("the screen step's adb calls were:\n" + "\n".join(seen))
    kept = os.path.join(work, "1-started-with-the-screen-off-then-on.png")
    if "started with the screen off, then on: 64x32" not in text or not os.path.isfile(kept) or open(kept, "rb").read(8) != b"\x89PNG\r\n\x1a\n":
        failures.append("the screen step's first picture is missing: " + text)
    call(quick, 5, "FAILED: nothing of the app is drawn", {"JAGE_STANDIN_ADB_SCENARIO": "picture-black"})
    call(quick, 5, "FAILED: the app's window is not the focused one (mCurrentFocus=Window{1 u0 NotificationShade})", {"JAGE_STANDIN_ADB_SCENARIO": "focus-shade"})
    call(quick + ["--ready", "a line that never comes", "--timeout", "1"], 3, "no 'a line that never comes' within 1.0 s", {"JAGE_STANDIN_ADB_SCENARIO": "silent"})
    call(quick + ["--pictures", os.path.join(work, "no-folder")], 2, "refused: --pictures names no folder")
    # the budget run: two starts, the marks' medians against their budgets, the player's memory line and the PSS, the package stopped
    budget = ["--serial", "R5CX", "--apk", apk, "--package", "a.b", "--starts", "2", "--settle-seconds", "0", "--timeout", "20"]
    text = call(budget + ["--start-budget", "first_frame_presented=750", "--start-budget", "game_code_loaded=3000", "--start-budget", "displayed=700", "--memory-budget"], 0,
                "memory: PSS 200.0 MiB of footprint budget 253.5 MiB")
    for want in ["start first_frame_presented: median 700 ms (700, 700), budget 750 ms", "start game_code_loaded: median 2500 ms (2500, 2500), budget 3000 ms",
                 "start displayed: median 640 ms (640, 640), budget 700 ms",
                 "memory: engine-owned 90.0 MiB of budget 125.5 MiB, tier low at 1920x1200"]:
        if want not in text:
            failures.append("the budget run lacks '" + want + "':\n" + text)
    with open(calls, encoding="utf-8") as f:
        seen = f.read().splitlines()
    one = ["-s R5CX shell am force-stop a.b", "-s R5CX shell input keyevent KEYCODE_WAKEUP", "-s R5CX shell wm dismiss-keyguard",
           "-s R5CX shell input keyevent KEYCODE_SHIFT_LEFT", "-s R5CX shell input keyevent KEYCODE_SHIFT_LEFT", "-s R5CX logcat -c",
           "-s R5CX shell 'am' 'start' '-S' '-W' '-n' 'a.b/" + ACTIVITY + "'", "-s R5CX logcat -v tag jage:V *:S"]
    if seen != ["-s R5CX get-state", "-s R5CX install -r -t " + apk, "-s R5CX logcat -c"] + one + one + ["-s R5CX shell dumpsys meminfo a.b", "-s R5CX shell am force-stop a.b"]:
        failures.append("the budget run's adb calls were:\n" + "\n".join(seen))
    call(budget + ["--start-budget", "first_frame_presented=650"], 6, "start first_frame_presented: median 700 ms (700, 700), budget 650 ms; FAILED: over the budget")
    call(budget + ["--memory-budget"], 6, "memory: PSS 300.0 MiB of footprint budget 253.5 MiB; FAILED: over the budget", {"JAGE_STANDIN_ADB_SCENARIO": "pss-high"})
    call(budget + ["--start-budget", "displayed=700"], 6, "start displayed: median 900 ms (900, 900), budget 700 ms; FAILED: over the budget", {"JAGE_STANDIN_ADB_SCENARIO": "displayed-slow"})
    call(budget + ["--start-budget", "no_such_mark=100"], 6, "start no_such_mark: FAILED: 2 of 2 starts logged no such mark")
    call(budget + ["--start-budget", "first_frame_presented"], 2, "refused: --start-budget takes <startup mark>=<milliseconds above 0>")
    call(budget + ["--memory-budget", "--sleep-wake"], 2, "refused: --sleep-wake and the budget run are two runs")
    for f in failures:
        print("FAIL " + f)
    print(("device_smoke self-test: " + str(len(failures)) + " failures") if failures else "device_smoke self-test: all cases pass")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
