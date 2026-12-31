#!/usr/bin/env python3
"""player.start_gate (manual 26, "Start gate"):
Verifies [assembly: Jage.StartGate(typeof(T))] BeforeWindow() in:
1. CoreCLR (`jage play --headless`): localized refusal via LocalizationManager.Current,
   P/Invoke into player.native_libraries, run-mode and arg queries, quiet exit 0,
   pass-through preserving static state and localization into IGame.Setup,
   and rejection of Application.RefuseStart outside BeforeWindow().
2. Analyzer diagnostic JAGE0020 on a StartGate target missing static void BeforeWindow().
3. Built NativeAOT player (`jage build`, when AOT is enabled): manifest player.start_gate=true,
   refusal within 5 s offscreen (exit 76, localized German text in stderr and player.log,
   startup report carrying failure + manifest_verified + content_check_started + content_verified +
   start_gate and no window_created / first_frame_presented), quiet exit 0 within 5 s,
   pass-through preserving native P/Invoke static state and localization into IGame.Setup,
   and a control build without a StartGate carrying no start_gate flag or mark.
Usage: start_gate.py <jage> <plugin> <out> <platform> <rid> <aot>"""
import atexit
import json
import os
import shutil
import signal
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from child_stop import start_child, stop_children  # noqa: E402

JAGE = os.path.abspath(sys.argv[1])
PLUGIN = os.path.abspath(sys.argv[2])
OUT = os.path.abspath(sys.argv[3])
PLATFORM = sys.argv[4]
RID = sys.argv[5]
AOT = sys.argv[6].upper() in ("1", "ON", "TRUE", "YES")

WAIT = 180
EXPORT_WAIT = 600  # a full NativeAOT export on a loaded shared host
running = []


def stop_all():
    stop_children(running)


def terminated(signum, frame):
    stop_all()
    sys.exit(128 + signum)


atexit.register(stop_all)
signal.signal(signal.SIGTERM, terminated)
if hasattr(signal, "SIGHUP"):
    signal.signal(signal.SIGHUP, terminated)


def fail(msg):
    stop_all()
    print("player.start_gate: " + msg)
    sys.exit(1)


def env_for(tag, extra=None):
    h = os.path.join(OUT, "home-" + tag)
    os.makedirs(h, exist_ok=True)
    env = dict(os.environ, CI="1")
    env.pop("JAGE_USER_CACHE_DIR", None)
    env.pop("JAGE_USER_DATA_DIR", None)
    env.update(
        HOME=h,
        XDG_DATA_HOME=os.path.join(h, "data"),
        XDG_CACHE_HOME=os.path.join(h, "cache"),
        APPDATA=os.path.join(h, "roaming"),
        LOCALAPPDATA=os.path.join(h, "local"),
    )
    if extra:
        env.update(extra)
    return env, h


def log_paths(home, product):
    if os.name == "nt":
        return [os.path.join(home, "roaming", product, "client", "player.log")]
    if sys.platform == "darwin":
        return [
            os.path.join(home, "Library", "Application Support", product, "client", "player.log"),
            os.path.join(home, "Library", "Logs", product, "client", "player.log"),
        ]
    return [os.path.join(home, "data", product, "client", "player.log")]


def read_logs(paths):
    text = ""
    for p in paths:
        try:
            with open(p, encoding="utf-8", errors="replace") as f:
                text += f.read()
        except OSError:
            pass
    return text


def run_cmd(args, env, timeout_s, what):
    t0 = time.monotonic()
    p = start_child(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
    running.append(p)
    try:
        out, err = p.communicate(timeout=timeout_s)
    except subprocess.TimeoutExpired:
        stop_children([p])
        fail(f"{what} timed out after {timeout_s:.1f}s")
    dt = time.monotonic() - t0
    return p.returncode, out, err, dt


def layout_of(build_dir):
    apps = [n for n in os.listdir(build_dir) if n.endswith(".app")]
    if apps:
        name = apps[0][:-4]
        return os.path.join(build_dir, apps[0], "Contents", "Resources"), os.path.join(build_dir, apps[0], "Contents", "MacOS", name)
    return build_dir, os.path.join(build_dir, "jage-player.exe" if os.name == "nt" else "jage-player")


def write_project(proj_dir, name, cs_source, with_plugin=True):
    os.makedirs(os.path.join(proj_dir, "scenes", "main"), exist_ok=True)
    os.makedirs(os.path.join(proj_dir, "localization"), exist_ok=True)
    os.makedirs(os.path.join(proj_dir, "source"), exist_ok=True)
    player_cfg = {
        "product_name": name,
        "version": "1.0.0",
        "default_width": 320,
        "default_height": 200,
    }
    if with_plugin:
        plugin_name = os.path.basename(PLUGIN)
        native_dir = os.path.join(proj_dir, "native", RID)
        os.makedirs(native_dir, exist_ok=True)
        shutil.copy2(PLUGIN, os.path.join(native_dir, plugin_name))
        player_cfg["native_libraries"] = {RID: [f"native/{RID}/{plugin_name}"]}
    proj = {
        "format": "jage-project",
        "version": 1,
        "name": name,
        "documents": [{"name": "main", "kind": "scene", "path": "scenes/main", "boot": True, "persistent": False}],
        "settings": {
            "default_licence": "proprietary",
            "time": {"base_rate_hz": 60.0},
            "player": player_cfg,
        },
        "profiles": [
            {"name": "desktop", "settings": {}},
            {"name": "server", "settings": {}},
        ],
    }
    scene = {"format": "jage-scene", "version": 2, "name": "main", "kind": "scene", "singletons": {}, "objects": [], "next_id": 1}
    loc_src = {
        "format": "jage-localization",
        "version": 1,
        "name": "default",
        "case_insensitive": False,
        "missing_policy": "fallback",
        "base_language": "en",
        "languages": [
            {"code": "en", "name": "English", "native_name": "English", "enabled": True, "right_to_left": False, "fallbacks": []},
            {"code": "de", "name": "German", "native_name": "Deutsch", "enabled": True, "right_to_left": False, "fallbacks": []},
        ],
        "terms": {
            "gate.title": {"type": "text", "description": "refusal title"},
            "gate.body": {"type": "text", "description": "refusal body"},
        },
    }
    loc_en = {"format": "jage-language", "version": 1, "code": "en", "terms": {"gate.title": {"value": "Steam required"}, "gate.body": {"value": "Please start Steam first."}}}
    loc_de = {"format": "jage-language", "version": 1, "code": "de", "terms": {"gate.title": {"value": "Steam erforderlich"}, "gate.body": {"value": "Bitte starte zuerst Steam."}}}
    with open(os.path.join(proj_dir, "project.json"), "w", encoding="utf-8") as f:
        json.dump(proj, f, indent=2)
    with open(os.path.join(proj_dir, "scenes", "main", "scene.json"), "w", encoding="utf-8") as f:
        json.dump(scene, f, indent=2)
    with open(os.path.join(proj_dir, "localization", "source.json"), "w", encoding="utf-8") as f:
        json.dump(loc_src, f, indent=2)
    with open(os.path.join(proj_dir, "localization", "en.json"), "w", encoding="utf-8") as f:
        json.dump(loc_en, f, indent=2)
    with open(os.path.join(proj_dir, "localization", "de.json"), "w", encoding="utf-8") as f:
        json.dump(loc_de, f, indent=2)
    with open(os.path.join(proj_dir, "source", "GateGame.cs"), "w", encoding="utf-8") as f:
        f.write(cs_source)


GATE_CS = """using System;
using System.Runtime.InteropServices;
using System.Text;
using Jage;

[assembly: Jage.Game(typeof(GateSample.Game))]
[assembly: Jage.StartGate(typeof(GateSample.SteamGate))]

namespace GateSample
{
    public static class NativeProbe
    {
        [DllImport("jage_testplugin", CallingConvention = CallingConvention.Cdecl)]
        private static extern uint jage_testplugin_checksum(byte[] data, uint size);

        public static uint Checksum(string text)
        {
            byte[] bytes = Encoding.UTF8.GetBytes(text);
            return jage_testplugin_checksum(bytes, (uint)bytes.Length);
        }
    }

    public static class SteamGate
    {
        public static uint Token;
        public static int Runs;

        public static void BeforeWindow()
        {
            Runs++;
            Token = NativeProbe.Checksum("jage-start-gate");
            string mode = Environment.GetEnvironmentVariable("GATE_MODE") ?? "pass";
            string lang = Environment.GetEnvironmentVariable("GATE_LANG") ?? "en";
            LocalizationManager.Current.DeviceLanguageOverride = lang;
            LocalizationManager.Current.Initialize();
            string title = LocalizationManager.Current.Localize("gate.title");
            string body = LocalizationManager.Current.Localize("gate.body");
            string argsJoined = string.Join("|", Application.CommandLineArgs);
            Log.Info("gate", $"before_window mode={mode} lang={LocalizationManager.Current.LanguageCode} token={Token} runs={Runs} debug={Application.IsDebugBuild} batch={Application.IsBatchMode} headless={Application.IsHeadless} offscreen={Application.IsOffscreen} server={Application.IsServer} ingate={Application.IsInStartGate} args={argsJoined}");
            if (mode == "refuse")
            {
                Application.RefuseStart(title, body, 76);
                Log.Error("gate", "unreachable after RefuseStart");
            }
            if (mode == "restart")
            {
                Application.RefuseStart(0);
                Log.Error("gate", "unreachable after quiet RefuseStart");
            }
        }
    }

    public sealed class Game : IGame
    {
        public void Setup(GameSetup game)
        {
            Application.RefuseStart("Bad", "Must be ignored in Setup", 76);
            Log.Info("gate", $"setup token={SteamGate.Token} runs={SteamGate.Runs} lang={LocalizationManager.Current.LanguageCode} ingate={Application.IsInStartGate}");
        }
    }
}
"""

BAD_GATE_CS = """using Jage;

[assembly: Jage.Game(typeof(BadSample.Game))]
[assembly: Jage.StartGate(typeof(BadSample.MissingMethodGate))]

namespace BadSample
{
    public static class MissingMethodGate { }

    public sealed class Game : IGame
    {
        public void Setup(GameSetup game) { }
    }
}
"""


def expected_checksum(text):
    h = 2166136261
    for b in text.encode("utf-8"):
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def load_report(path):
    if not os.path.exists(path):
        fail(f"missing startup report {path}")
    with open(path, encoding="utf-8") as f:
        data = json.load(f)
    marks = [e["name"] for e in data.get("events", [])]
    return data, marks


def main():
    if os.path.exists(OUT):
        shutil.rmtree(OUT)
    os.makedirs(OUT, exist_ok=True)
    token = expected_checksum("jage-start-gate")

    gate_proj = os.path.join(OUT, "gate-proj")
    write_project(gate_proj, "GateGame", GATE_CS, with_plugin=True)

    # 1. Pre-build C# once so CoreCLR play runs are fast and deterministic.
    env_b, _ = env_for("script-build")
    rc, out, err, _ = run_cmd([JAGE, "script", "build", gate_proj], env_b, WAIT, "jage script build gate-proj")
    if rc != 0:
        fail(f"jage script build gate-proj failed ({rc}):\n{out}\n{err}")

    # 2. Analyzer diagnostic JAGE0020 on invalid StartGate target.
    bad_proj = os.path.join(OUT, "bad-proj")
    write_project(bad_proj, "BadGate", BAD_GATE_CS, with_plugin=False)
    env_bad, _ = env_for("bad-build")
    rc, out, err, _ = run_cmd([JAGE, "script", "build", bad_proj], env_bad, WAIT, "jage script build bad-proj")
    if rc == 0 or "JAGE0020" not in (out + err):
        fail(f"expected JAGE0020 diagnostic for bad StartGate, got rc={rc}:\n{out}\n{err}")

    # 3. CoreCLR `jage play --headless`: refuse (German), restart (0), pass-through.
    sr_hl_ref = os.path.join(OUT, "sr-hl-refuse.json")
    env, home = env_for("hl-refuse", {"GATE_MODE": "refuse", "GATE_LANG": "de"})
    rc, out, err, dt = run_cmd([JAGE, "play", gate_proj, "--headless", "--startup-report", sr_hl_ref, "--", "--gate-arg=42"], env, WAIT, "jage play headless refuse")
    if rc != 76:
        fail(f"headless refuse expected exit 76, got {rc} (out={out} err={err})")
    if "Bitte starte zuerst Steam." not in err:
        fail(f"headless refuse missing German body on stderr: {err}")
    log = read_logs(log_paths(home, "GateGame"))
    if "Bitte starte zuerst Steam." not in log or f"token={token}" not in log or "headless=True" not in log or "offscreen=False" not in log or "ingate=True" not in log or "--gate-arg=42" not in log or "unreachable" in log:
        fail(f"headless refuse log mismatch:\n{log}")
    rep, marks = load_report(sr_hl_ref)
    if rep.get("failure") != "Bitte starte zuerst Steam." or "start_gate" not in marks or "window_created" in marks or "first_frame_presented" in marks:
        fail(f"headless refuse report mismatch: failure={rep.get('failure')} marks={marks}")

    sr_hl_rst = os.path.join(OUT, "sr-hl-restart.json")
    env, home = env_for("hl-restart", {"GATE_MODE": "restart"})
    rc, out, err, _ = run_cmd([JAGE, "play", gate_proj, "--headless", "--startup-report", sr_hl_rst], env, WAIT, "jage play headless restart")
    if rc != 0:
        fail(f"headless restart expected exit 0, got {rc} (out={out} err={err})")
    rep, marks = load_report(sr_hl_rst)
    if "start_gate" not in marks or "window_created" in marks or "first_frame_presented" in marks:
        fail(f"headless restart report mismatch: marks={marks}")

    sr_hl_pass = os.path.join(OUT, "sr-hl-pass.json")
    env, home = env_for("hl-pass", {"GATE_MODE": "pass", "GATE_LANG": "de"})
    rc, out, err, _ = run_cmd([JAGE, "play", gate_proj, "--headless", "--frames", "2", "--startup-report", sr_hl_pass], env, WAIT, "jage play headless pass")
    if rc != 0:
        fail(f"headless pass expected exit 0, got {rc} (out={out} err={err})")
    log = read_logs(log_paths(home, "GateGame"))
    if f"setup token={token} runs=1 lang=de ingate=False" not in log:
        fail(f"headless pass did not preserve static state and localization into Setup:\n{log}")
    if "Application.RefuseStart may only be called from" not in log:
        fail(f"headless pass missing Error diagnostic for RefuseStart outside BeforeWindow:\n{log}")
    rep, marks = load_report(sr_hl_pass)
    if "start_gate" not in marks or "game_code_loaded" not in marks or marks.index("start_gate") >= marks.index("game_code_loaded"):
        fail(f"headless pass mark order mismatch: {marks}")

    # 4. Built NativeAOT player (when AOT is enabled).
    if AOT:
        build_gate = os.path.join(OUT, "built-gate")
        env_bg, _ = env_for("build-gate")
        rc, out, err, _ = run_cmd([JAGE, "build", gate_proj, "--platform", PLATFORM, "--out", build_gate, "--symbols", os.path.join(OUT, "sym-gate")], env_bg, EXPORT_WAIT, "jage build gate-proj")
        if rc != 0:
            fail(f"jage build gate-proj failed ({rc}):\n{out}\n{err}")
        layout, exe = layout_of(build_gate)
        with open(os.path.join(layout, "manifest.json"), encoding="utf-8") as f:
            manifest = json.load(f)
        if manifest.get("player", {}).get("start_gate") is not True:
            fail(f"built manifest missing player.start_gate=true: {manifest.get('player')}")

        # Refuse case under 5 s kill timer (offscreen, no box, German localization, exit 76).
        sr_aot_ref = os.path.join(OUT, "sr-aot-refuse.json")
        env, home = env_for("aot-refuse", {"GATE_MODE": "refuse", "GATE_LANG": "de"})
        rc, out, err, dt = run_cmd([exe, "--offscreen", "--startup-report", sr_aot_ref, "--", "--steam-probe=1"], env, 5.0, "built player refuse offscreen")
        if rc != 76:
            fail(f"built refuse expected exit 76, got {rc} in {dt:.2f}s (out={out} err={err})")
        if "Bitte starte zuerst Steam." not in err:
            fail(f"built refuse missing German body on stderr: {err}")
        log = read_logs(log_paths(home, "GateGame"))
        if "Bitte starte zuerst Steam." not in log or f"token={token}" not in log or "offscreen=True" not in log or "headless=False" not in log or "debug=False" not in log or "--steam-probe=1" not in log or "unreachable" in log:
            fail(f"built refuse log mismatch:\n{log}")
        rep, marks = load_report(sr_aot_ref)
        for req in ("manifest_verified", "content_check_started", "content_verified", "start_gate"):
            if req not in marks:
                fail(f"built refuse missing mark {req}: {marks}")
        if not (marks.index("manifest_verified") < marks.index("content_verified") < marks.index("start_gate")):
            fail(f"built refuse mark order wrong: {marks}")
        if rep.get("failure") != "Bitte starte zuerst Steam." or "window_created" in marks or "first_frame_presented" in marks:
            fail(f"built refuse report mismatch: failure={rep.get('failure')} marks={marks}")

        # Quiet restart case under 5 s kill timer (exit 0, no box, no window_created).
        sr_aot_rst = os.path.join(OUT, "sr-aot-restart.json")
        env, home = env_for("aot-restart", {"GATE_MODE": "restart"})
        rc, out, err, dt = run_cmd([exe, "--offscreen", "--startup-report", sr_aot_rst], env, 5.0, "built player restart offscreen")
        if rc != 0:
            fail(f"built restart expected exit 0, got {rc} in {dt:.2f}s (out={out} err={err})")
        rep, marks = load_report(sr_aot_rst)
        if "start_gate" not in marks or "window_created" in marks or "first_frame_presented" in marks:
            fail(f"built restart report mismatch: marks={marks}")

        # Pass-through case: static Token and localization survive into IGame.Setup, normal marks.
        pass_flag = "--headless" if PLATFORM == "linux" else "--offscreen"
        sr_aot_pass = os.path.join(OUT, "sr-aot-pass.json")
        env, home = env_for("aot-pass", {"GATE_MODE": "pass", "GATE_LANG": "de"})
        rc, out, err, _ = run_cmd([exe, pass_flag, "--frames", "2", "--fixed-hz", "60", "--startup-report", sr_aot_pass], env, WAIT, "built player pass")
        if rc != 0:
            fail(f"built pass expected exit 0, got {rc} (out={out} err={err})")
        log = read_logs(log_paths(home, "GateGame"))
        if f"setup token={token} runs=1 lang=de ingate=False" not in log:
            fail(f"built pass did not preserve static state and localization into Setup:\n{log}")
        if "Application.RefuseStart may only be called from" not in log:
            fail(f"built pass missing Error diagnostic for RefuseStart outside BeforeWindow:\n{log}")
        rep, marks = load_report(sr_aot_pass)
        if "start_gate" not in marks or "first_game_frame" not in marks or marks.index("start_gate") >= marks.index("first_game_frame"):
            fail(f"built pass mark order wrong: {marks}")

    print("player.start_gate: ok")


if __name__ == "__main__":
    main()
