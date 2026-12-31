#!/usr/bin/env python3
"""The test game's APK as `jage build --platform android` makes it, checked with the Android SDK's own tools (manual 28, "Android").
Builds the C++ test game twice with the host's jage and one debug key selected by JAGE_ANDROID_DEBUG_KEYSTORE inside the work folder and fails with one line per broken rule.
It runs in parts, one ctest entry each (--part, every part in order without it): cpp builds (a) into an empty shader cache and makes the
fixture every other part reads (out-a's APK, project-a's shader cache, the debug key); twin-even, twin-odd, kiosk, test-scene, keystore,
ar-kiosk, csharp, java and installed follow. The twins each take one half of (a)'s shader keys (by the parity of the key's last digit) from (a) and
compile the other half cold, so together they compile the whole Android pack a second time; every other copy starts from (a)'s
compiled shaders and plays its census again. Every copy of the test game ships tier low alone, the mobile family's, so its census plays the boot scene and Arena once
each; the part test-scene adds the project's own census run of the renderer's test scene, and the part keystore ships the profile's
three tiers and plays each. The rules:
  - apksigner verify accepts the APK with a scheme v2 or newer signature (developer.android.com/tools/apksigner);
  - aapt2 dump badging names the package, minSdkVersion 25, the pinned target SDK, the activity and native-code 'arm64-v8a' 'armeabi-v7a';
  - zipalign -c -P 16 4 passes, every native library in lib/arm64-v8a and lib/armeabi-v7a is stored uncompressed, and the ELF check passes per ABI
    (16 KiB on arm64-v8a, 4 KiB on armeabi-v7a; developer.android.com/tools/zipalign; developer.android.com/guide/practices/page-sizes);
  - each ABI's player library exports ANativeActivity_onCreate, jage_android_main and jage_android_accepts_arguments and imports ANativeActivity_setWindowFlags (player.keep_screen_on);
  - assets/jage-assets.idx lists every entry below assets/ and nothing else;
  - `jage verify <apk>` reads the APK as the device's player does (its assets the layout, its libraries in the package on 16 KiB
    boundaries) and finds every file, chunk and library of both ABIs in the signed manifest intact;
  - both output folders use the same debug certificate, contain no keystore, and produce the same APK bytes;
  - kiosk builds carry their receivers, policy resource, HOME/DEFAULT, boot permission and provisioning command, and an activity that
    keeps the screen on from onCreate (Window.addFlags, player.keep_screen_on follows the kiosk); the ordinary activity does not;
  - switching kiosk off in the same folder restores the ordinary APK bytes and removes its generated sources;
  - every APK carries the merged target runtimes' complete, sorted licence texts, with NativeAOT (both ABIs) and ARCore exactly when packed and no host tools;
  - the ordinary APK carries no AR token in its manifest, classes.dex, libraries or notices;
  - the ordinary APK has no speech shell (JageSpeech, the TTS_SERVICE query); the AR kiosk sets player.speech and has both, in one queries element;
  - the ordinary APK has no gallery and share shell (JageShare, JageShareProvider, the storage permission up to API 28, the provider); the AR
    kiosk sets player.share and has all of them (manual 04, "Gallery and share sheet");
  - the ordinary APK has no vibrator shell (JageHaptics, the VIBRATE permission); the AR kiosk sets player.haptics and has both
    (manual 04, "Device haptics");
  - the ordinary APK and the AR kiosk carry JageCallback in classes.dex, the shell class through which Java calls back (manual 04, "Java callbacks");
  - an AR kiosk build (player.android_kiosk true, player.android_ar required) passes the rules above, the kiosk checks and the AR checks:
    ARCore's manifest entries (aapt2 dump badging and xmltree), both ARCore libraries in lib/arm64-v8a and lib/armeabi-v7a, classes.dex with the shell's
    AR and kiosk members, the AAR's classes and their R class, and the ARCore SDK's licence in the notices (manual 28, "ARCore");
  - the development (kiosk) APK holds each runtime's lib/<abi>/libVkLayer_khronos_validation.so stored on a 16 KiB boundary with its
    bytes and the Vulkan-ValidationLayers licence in its notices, the release APK no libVkLayer library and no such notice (manual 28,
    "The validation layer").
The part bundle (manual 28, "Android store bundle") needs bundletool 1.18.3 in JAGE_BUNDLETOOL: unset, it is skipped (exit 77) in one line; set to
another file or none, it fails. It builds the test game with --bundle and a --bundletool named relative to the working directory (the report names
the absolute jar), then with player.android_asset_packs and a per-run upload keystore on release-keyed runtimes twice by apksigner and once with
--bundle-signer jarsigner; --release --bundle without --keystore exits 2. Each bundle passes bundletool validate and jarsigner -verify (signature
files before the entries) and, read as a zip: the entries in name order, BundleConfig.pb (bundletool 1.18.3, the ABI split negated, libraries
uncompressed and 16 KB aligned, every entry of the stored rule in uncompressedGlob), the base module's proto manifest (no debuggable, no testOnly in
a release), resources, dex, both ABIs' libraries and assets with the asset index, the asset packs' modules, every entry outside META-INF in
MANIFEST.MF with its digest; the APK beside the debug bundle equals (a)'s bytes, the two apksigner upload bundles are the same bytes, the upload
key's password is in no output and no file below the build folders; universal APKs made from the debug bundle with aapt2 convert, zipalign and
apksigner and by bundletool build-apks --mode=universal, and bundletool's from the upload bundle (the asset pack fused, versionCode 7), pass the
APK rules above.
The part java (player.android_java, manual 28 "A project's own Java") copies tests/testgame/android-java into a copy of the test game as
android/ with a class jar it compiles from tests/testgame/android-java-library and 34 generated classes of 2000 methods each, so d8 writes
classes2.dex and on, and names the package com.silentfuture.testgame: built twice into two folders, the two APKs are the same bytes and pass the
rules above; the manifest holds the project's receivers, job service, second activity, permissions, queries, meta-data and application
property, the shell's activity showWhenLocked, its property and the project's meta-data beside the engine's lib_name; the project's
policy resource with support-transfer-ownership is linked and referenced; every project, library and R class is in a dex file, and
classes.dex, classes2.dex and on follow the manifest; in the output folder of the first twin player.android_java {} gives (a)'s entries
outside assets/ (project.json is content, packed as it is); a source of the shell's package is refused
before a file is written.
Every build packs the test game's own native libraries (--plugin and --plugin-arm32, player.native_libraries, manual 28 "Native libraries"):
the APK holds both stored in lib/arm64-v8a and lib/armeabi-v7a with their bytes and export, and a 4 KiB arm64 copy, a 1 KiB arm32 copy, an x86-64
copy, an unknown ABI, a missing armeabi-v7a plugin, a missing armeabi-v7a runtime and a missing armeabi-v7a module are each refused before an APK is made.
With --assembly it builds the C# test game alone twice, each build compiling its C# with NativeAOT for android-arm64 and android-arm into an
empty cache of its own (manual 22, "Android"), checks that APK by the same rules, and fails when the libraries or the two APKs
differ, when either ABI's libJageGame.so does not export jage_game_entry, jage_game_exit and JNI_OnLoad, is not named libJageGame.so in DT_SONAME,
needs a library beyond the system's libc, libm, libdl and liblog, holds .NET's OpenSSL shim (its "No usable version of libssl was found",
after which the process ends) or lacks .NET's Android cryptography (its java/security/MessageDigest), which JNI_OnLoad starts and the test
game's Crypto.cs calls; the C# APK's dex files hold the three classes of net.dot.android.crypto that cryptography calls, and an APK without C# holds none.
Before them it builds against a copy of the arm64 runtime whose aot entry names linux-bionic-arm64, which jage build refuses with the reason and no APK.
The part installed builds the C# test game's APK with an installed engine alone (manual 01, "Installing the engine"): `cmake --install` of the
host build tree (--host-build, with --cmake), both Android runtimes placed in player/runtimes/android-<abi> as the target jage_player_runtimes does, each
with the NativeAOT pack its `aot` entry names in its folder nuget, the only package source beside the install's share/jage/nuget, and
`jage build --platform android` of that install without --runtime, with none of the session's engine variables and an empty
NativeAOT cache of its own, checked by the rules above.
A product keystore (--keystore) is refused without --release, whose content everybody could sign, and accepted with it: the content signed
with a fixed test seed (JAGE_BUILD_SIGNING_KEY), whose public half the build writes into the players of both ABIs, the APK signed by the
keystore, `app_signing` release, checked by the rules above with `jage verify --key <that key>` (manual 28, "Signing").
A tool that is not there is named with how to provide it, and the test fails.
The work folder is --work, or with JAGE_TEST_TEMP_ROOT set (the CI's tmpfs, manual 01 "Temp folders") android-apk-<name of the build
folder that holds --work> under that root, beside the tests' HOME: every build writes its files with fsync, which on the runner's shared
disk waits for every neighbour job's writes. --self-test checks that choice and nothing else.
Every step prints its name when it starts and its wall time with jage build's stage times when it ends, flushed, so a test killed by its
timeout names the step it was in.
Usage: check_apk.py --jage <host jage> --root <source tree> --runtime <arm64 runtime> --runtime-arm32 <arm32 runtime>
       --module <arm64 lib.so> --module-arm32 <arm32 lib.so> --census-module <host test game>
       --plugin <arm64 lib.so> --plugin-arm32 <arm32 lib.so> --readelf <llvm-readelf> --work <dir>
       [--assembly <TestGame.dll>] [--host-build <host build tree> --cmake <cmake>] [--evidence <dir>] [--part <part>] | --self-test;
       the SDK is ANDROID_HOME, the JDK JAVA_HOME, the NDK ANDROID_NDK_ROOT
       or the SDK's ndk/<version>."""
import argparse
import base64
import fnmatch
import hashlib
import io
import json
import os
import pathlib
import re
import secrets
import shutil
import subprocess
import sys
import time
import zipfile

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from project_copy import PER_PROCESS_FILES, copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

STARTED = time.monotonic()
PACKAGE = ""  # the test game's Android package, test_game_package()
PARTS = ("cpp", "twin-even", "twin-odd", "kiosk", "test-scene", "keystore", "ar-kiosk", "csharp", "java", "installed", "bundle")


def test_game_package(root):
    """the test game's player.android_package, or its bundle identifier made a Java package by the exporter's rule (manual 28, "Settings")"""
    player = json.loads((root / "tests/testgame/project/project.json").read_text(encoding="utf-8"))["settings"]["player"]
    if player.get("android_package"):
        return player["android_package"]
    source = (root / "engine/build/src/exporters/android/apk.cpp").read_text(encoding="utf-8")
    keywords = set(re.findall(r'"(\w+)"', re.search(r"kJavaKeywords\[\] = \{([^}]*)\}", source).group(1)))
    parts = []
    for part in player["bundle_identifier"].split("."):
        part = "".join(ch.lower() if ch.isascii() and ch.isalnum() else "_" for ch in part)
        part = part if part and "a" <= part[0] <= "z" else "a" + part
        parts.append(part + "_" if part in keywords else part)
    return ".".join(parts) if len(parts) > 1 else "com." + parts[0]


def pins(root):
    header = (root / "engine/build/include/jage/build/android.hpp").read_text(encoding="utf-8")
    def value(name):
        return re.search(name + r' = "?([^";]+)"?;', header).group(1)
    return value("kBuildTools"), value("kPlatform"), value("kTargetSdk"), value("kMinSdk")


def missing_tools(args, build_tools, platform):
    exe = ".exe" if os.name == "nt" else ""
    missing = []
    if not pathlib.Path(args.jage).is_file():
        missing.append(f"the host jage at {args.jage}: build the target jage of the host preset (macos-clang, linux-clang) or configure with -DJAGE_ANDROID_HOST_JAGE=<jage>")
    sdk = os.environ.get("ANDROID_HOME", "")
    if not sdk:
        missing.append(f"the Android SDK: set ANDROID_HOME, with sdkmanager \"build-tools;{build_tools}\" \"platforms;{platform}\" installed")
    else:
        for tool in (f"aapt2{exe}", f"zipalign{exe}", "lib/apksigner.jar"):
            if not (pathlib.Path(sdk) / "build-tools" / build_tools / tool).is_file():
                missing.append(f"build-tools {build_tools} ({tool}): sdkmanager \"build-tools;{build_tools}\"")
                break
    java = pathlib.Path(os.environ.get("JAVA_HOME", "")) / "bin" / f"java{exe}"
    if not os.environ.get("JAVA_HOME") or not java.is_file():
        missing.append("a JDK 17 or newer: set JAVA_HOME")
    for name, path, preset in (
        ("the arm64 Android runtime's player", args.runtime + "/libjage_player.so", "android-arm64"),
        ("the arm32 Android runtime's player", args.runtime_arm32 + "/libjage_player.so", "android-arm32"),
        ("the arm64 test game's library", args.module, "android-arm64"),
        ("the arm32 test game's library", args.module_arm32, "android-arm32"),
        ("llvm-readelf of the NDK", args.readelf, "android-arm64"),
    ):
        if not pathlib.Path(path).is_file():
            missing.append(f"{name} at {path}: build the preset {preset}")
    if args.assembly and not pathlib.Path(args.assembly).is_file():
        missing.append(f"the C# test game at {args.assembly}: build the target jage_csharp of the host preset")
    if not pathlib.Path(args.census_module).is_file():
        missing.append(f"the host's test game at {args.census_module}, which the shader census plays: build the target jage_testgame of the host preset or configure with -DJAGE_ANDROID_HOST_GAME=<library>")
    return missing


def run(cmd, env=None):
    return subprocess.run(cmd, capture_output=True, text=True, env=env)


ABIS = ("arm64-v8a", "armeabi-v7a")
ANDROID_NOTICES = (
    "JAGE Engine",
    "Android NDK C++ runtime (libc++, libc++abi, libunwind, compiler-rt builtins)",
    "Android NDK Bionic start and end objects (crtbegin, crtend)", "Android native_app_glue", "Vulkan-Headers",
    "ACES reference transforms (aces-dev)", "AMD FidelityFX FSR 3.1", "Arm optimized-routines", "BakingLab ACES fitted curve", "Clipper2", "Fast Rounded Rectangle Shadows",
    "fdlibm", "GeographicLib", "GodotOceanWaves", "Jolt Physics", "Khronos PBR Neutral", "libsodium", "Manifold", "Manifold math.h (FreeBSD msun via musl)", "Manifold svd.h", "Mesa GLU", "meshoptimizer", "minimp3", "ngtcp2", "NVIDIA FXAA", "OpenEXR", "Opus", "picotls", "Roboto", "SDL_GameControllerDB", "stb_vorbis",
    "Unicode data (UCD 17, CLDR plurals, ICU thaidict.txt 79.1)", "webgl-noise",
)
NATIVEAOT_NOTICES = (
    ".NET NativeAOT runtime pack for Android (android-arm64)",
    ".NET NativeAOT runtime pack for Android (android-arm)",
)
ARCORE_NOTICE = "ARCore SDK for Android"
# what .NET's OpenSSL shim logs before it ends the process, and the Java classes its Android cryptography calls (manual 22, "Android")
OPENSSL_ABORT = b"No usable version of libssl was found"
DOTNET_CRYPTO_CLASSES = (b"Lnet/dot/android/crypto/DotnetProxyTrustManager;", b"Lnet/dot/android/crypto/DotnetX509KeyManager;", b"Lnet/dot/android/crypto/PalPbkdf2;")
MARK = b"JAGE Engine "
HOST_NOTICES = ("Slang", "SPIRV-Cross", "nanobind", "Roslyn (Microsoft.CodeAnalysis)", "Noto Naskh Arabic", ".NET runtime")


def notice_checks(runtimes, apk):
    """Every APK's complete target licences, merged across all packed ABI runtimes and selected by the libraries actually packed, and the engine mark in its manifest and players."""
    findings = []
    merged = {}
    for runtime in runtimes:
        catalogue = json.loads((pathlib.Path(runtime) / "runtime-notices.json").read_text(encoding="utf-8"))
        for row in catalogue["entries"]:
            key = (row["name"], row["feature"])
            if key in merged and merged[key]["text"] != row["text"]:
                findings.append(f"{apk}: conflicting notice text for {row['name']} across runtimes")
            merged[key] = row
    rows = list(merged.values())
    with zipfile.ZipFile(apk) as z:
        names = z.namelist()
        notice_file = "assets/THIRD_PARTY_NOTICES.txt"
        if notice_file not in names:
            return [f"{apk}: missing {notice_file}"]
        notices = z.read(notice_file).decode("utf-8")
        manifest = z.read("AndroidManifest.xml")
        if MARK not in manifest and MARK.decode().encode("utf-16-le") not in manifest:
            findings.append(f"{apk}: the manifest names no engine (io.jage.engine)")
        for player in (n for n in names if n.endswith("/libjage_player.so")):
            if MARK not in z.read(player):
                findings.append(f"{apk}: {player} holds no engine mark")
    if not notices.split("=" * 80 + "\n")[1].startswith("JAGE Engine "):
        findings.append(f"{apk}: the notices do not name JAGE Engine first")
    features = {""}
    if "lib/arm64-v8a/libJageGame.so" in names:
        features.add("csharp")
    if "lib/arm64-v8a/libarcore_sdk_c.so" in names:
        features.add("arcore")
    if VALIDATION_LAYERS[0] in names:
        features.add("validation")
    shipped = [r for r in rows if r["feature"] in features and (not r["file"] or "assets/" + r["file"] in names)]
    selected = sorted(shipped, key=lambda r: (r["name"] != "JAGE Engine", r["name"].lower()))
    required = list(ANDROID_NOTICES)
    if "csharp" in features:
        required.extend(NATIVEAOT_NOTICES)
    if "arcore" in features:
        required.append(ARCORE_NOTICE)
    for name in required:
        row = next((r for r in selected if r["name"] == name), None)
        if row is None or row["text"] not in notices:
            findings.append(f"{apk}: notices lack the complete licence text of {name}")
    for name in HOST_NOTICES + (() if "csharp" in features else NATIVEAOT_NOTICES) + (() if "arcore" in features else (ARCORE_NOTICE,)):
        if f"\n{name} " in notices:
            findings.append(f"{apk}: notices name unpacked {name}")
    expected = "Third-party software in JAGE and in the games built with it\n\n" + "".join(r["text"] for r in selected)
    if notices != expected:
        findings.append(f"{apk}: notices differ from the target's selected licence texts in name order behind JAGE Engine")
    if "assets/runtime-notices.json" in names:
        findings.append(f"{apk}: the unselected notice catalogue was packed")
    return findings


def begin(label):
    """the step's name before it runs, flushed, so a test killed by its timeout names the step it was in"""
    print(f"check_apk: [{time.monotonic() - STARTED:6.1f} s] {label} ...", flush=True)
    return time.monotonic()


def end(label, start, detail=""):
    print(f"check_apk: [{time.monotonic() - STARTED:6.1f} s] {label}: {time.monotonic() - start:.1f} s{detail}", flush=True)


def stages(output):
    """the stage times jage build reports, from its text or its --json output"""
    text = re.search(r"^\s*stages: ([^;]*);", output, re.M)
    if text:
        return text[1]
    try:
        return ", ".join(f"{k} {round(v * 1000)} ms" for k, v in json.loads(output).get("stages", {}).items())
    except ValueError:
        return ""


SHADER_CACHE = pathlib.Path("cache/build/shaders-android")


# a cache entry is <16-hex key>.bin (engine/shaders/src/compiler.cpp); the twins split the keys by the parity of their last digit
KEY_HALVES = {"even": "*[02468ace].bin", "odd": "*[13579bdf].bin"}


GLES_LISTS = {"glsl-es": b"cache/pipelines-gles.list", "glsl-es-indexed": b"cache/pipelines-gles-indexed.list"}


def pack_rows(log):
    """jage build's shader pack lines keyed by pack and target: (entries, pipelines, limits)"""
    return {(m[0], m[2]): (int(m[1]), int(m[3]), m[4]) for m in re.findall(r"shader pack (\S+): (\d+) entries for (\S+), (\d+) pipelines within (\S+)", log)}


def manifest_of(apk):
    with zipfile.ZipFile(apk) as z:
        return set(z.namelist()), (z.read("assets/manifest.json") if "assets/manifest.json" in z.namelist() else b"")


def shader_index_checks(manifest, gl_only=False):
    if not manifest:
        return ["the APK has no manifest listing the shader request indexes"]
    doc = json.loads(manifest)
    packs = doc["packs"]
    expected = {"cache/shaders/requests-gles.idx": "jage.shaders-gles"}
    sources = [r["path"] for r in doc["content"] if r["path"].lower().endswith((".slang", ".hlsl", ".hlsli", ".metal", ".msl"))]
    if sources:
        return [f"APK content includes shader sources: {sources[:5]}"]
    if not gl_only:
        expected["cache/shaders/requests.idx"] = "jage.shaders"
    rows = [r for r in doc["content"] if r["path"].startswith("cache/shaders/") and r["path"].endswith(".idx")]
    actual = {r["path"]: packs[r["pack"]]["name"] for r in rows}
    if actual != expected or len(rows) != len(expected) or any(r["size"] <= 16 for r in rows):
        return [f"shader request indexes {actual} in {len(rows)} rows, expected one populated index per pack {expected}"]
    return []


def gles_pack_checks(apk, log):
    """player.android_graphics_classes' default makes a SPIR-V pack and a GLSL ES pack of two forms, each form with its entries and its pipeline list (manual 28, "Android")"""
    findings = []
    names, manifest = manifest_of(apk)
    findings += shader_index_checks(manifest)
    for pack in ("assets/packs/jage.shaders.jagepack", "assets/packs/jage.shaders-gles.jagepack"):
        if pack not in names:
            findings.append(f"the APK holds no {pack}")
    for target, listed in GLES_LISTS.items():
        if listed not in manifest:
            findings.append(f"assets/manifest.json lists no {listed.decode()}: the GL pack holds no pipeline list for {target}")
    rows = pack_rows(log)
    for pack, target, limits in (("jage.shaders", "spirv", "vulkan-core"), ("jage.shaders-gles", "glsl-es", "gles30"), ("jage.shaders-gles", "glsl-es-indexed", "gles30")):
        got = rows.get((pack, target))
        if got is None or got[2] != limits or got[0] == 0 or got[1] == 0:
            findings.append(f"jage build reports {pack} for {target} as {got}, not entries and pipelines within {limits}")
    return findings


# jage build's report when no pass played its census
KEPT_CENSUS = "the previous build's census (its inputs unchanged"


def stage_ms(log, name):
    """a stage's milliseconds from jage build's text report, None when it did not run"""
    m = re.search(r"(?:^|[ ,])" + re.escape(name) + r" (\d+) ms", stages(log) or "")
    return int(m[1]) if m else None


def gles_variants(c):
    """(a) built again reuses both passes' censuses; the same project with player.android_graphics_classes ["gles"], started from (a)'s shaders,
    makes the GL pack alone without the indexed list, and with gles-indexed added in the same folder both forms from the census it kept"""
    findings, logs = [], {}
    again, log = build(c.args, "the C++ test game (a) again, into its own folder", c.work / "project-a", c.work / "out-a", [], c.env)
    logs["jage-build-again.txt"] = log
    if again is None:
        return [f"the second build of (a): {log}"], logs
    if KEPT_CENSUS not in log:
        findings.append(f"the second build of (a) played its census again (census {stage_ms(log, 'census')} ms, census-gles {stage_ms(log, 'census-gles')} ms): the memo of a pass did not hold")
    project, out = c.work / "project-gles", c.work / "out-gles"
    fresh(project, out)
    copy_project(c.root / "tests/testgame/project", project)
    for_check(project, c.args.plugin, c.args.plugin_arm32)
    # (a)'s shaders: this build checks the GL pass as the main one, its census still plays, its compiles are cache hits
    seed_shaders(c.work, project)
    settings_file = project / "project.json"
    data = json.loads(settings_file.read_text(encoding="utf-8"))
    data.setdefault("settings", {}).setdefault("player", {})["android_graphics_classes"] = ["gles"]
    settings_file.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    apk, log = build(c.args, "the C++ test game with the GL pack alone", project, out, [], c.env)
    logs["jage-build-gles-only.txt"] = log
    if apk is None:
        return findings + [f"the GL-only build: {log}"], logs
    with zipfile.ZipFile(apk) as z:
        names = set(z.namelist())
    if "assets/packs/jage.shaders-gles.jagepack" not in names or "assets/packs/jage.shaders.jagepack" in names:
        findings.append("the GL-only APK does not hold jage.shaders-gles alone")
    if "precompiled for glsl-es" not in log or stage_ms(log, "census") is None or stage_ms(log, "census-gles") is not None:
        findings.append("the GL-only build does not report its GL pass as the main pass (stages census and shaders, shaders precompiled for glsl-es)")
    manifest = manifest_of(apk)[1]
    findings += shader_index_checks(manifest, gl_only=True)
    if GLES_LISTS["glsl-es-indexed"] in manifest:
        findings.append("the APK of [\"gles\"] lists cache/pipelines-gles-indexed.list")
    # the indexed form added to the same folder takes its entries from the census already made
    data["settings"]["player"]["android_graphics_classes"] = ["gles", "gles-indexed"]
    settings_file.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    apk, log = build(c.args, "the C++ test game with the GL pack's two forms, its census kept", project, out, [], c.env)
    logs["jage-build-gles-both.txt"] = log
    if apk is None:
        return findings + [f"the GL build with gles-indexed added: {log}"], logs
    rows = pack_rows(log)
    if KEPT_CENSUS not in log:
        findings.append(f"adding gles-indexed played the census again ({stage_ms(log, 'census')} ms)")
    if ("jage.shaders-gles", "glsl-es") not in rows or ("jage.shaders-gles", "glsl-es-indexed") not in rows or not all(v in manifest_of(apk)[1] for v in GLES_LISTS.values()):
        findings.append(f"the GL build with gles-indexed added does not report and list both forms: {sorted(rows)}")
    return findings, logs


def shared_census_findings(project):
    """every census pass compiles into the SPIR-V pass's folder, so the GL pass's own folder holds its forms and no key of a census"""
    gles = project / pathlib.Path(str(SHADER_CACHE) + "-gles")
    shared = sorted({f.name for f in (project / SHADER_CACHE).glob("*.bin")} & {f.name for f in gles.glob("*.bin")})
    if shared:
        return [f"{SHADER_CACHE} and {gles.relative_to(project)} share {len(shared)} keys, so the GL census compiled into its own folder again: {shared[:5]}"]
    return []


def seed_shaders(work, project, cold=None):
    """the first build's compiled shaders in a copy's build cache: the copy's census still plays and its pack is still written and checked,
    its compiles are cache hits; with cold "even" or "odd" that half of the keys is left out, so the copy compiles it into an empty place"""
    left_out = (KEY_HALVES[cold],) if cold else ()
    shutil.copytree(work / "project-a" / SHADER_CACHE, project / SHADER_CACHE, ignore=shutil.ignore_patterns("pipelines-*.list", *PER_PROCESS_FILES, *left_out))
    # the GL pack's cache whole: the twins split the keys of every pass's census and take every GLSL ES entry from (a)
    gles = pathlib.Path(str(SHADER_CACHE) + "-gles")
    if (work / "project-a" / gles).is_dir():
        shutil.copytree(work / "project-a" / gles, project / gles, ignore=shutil.ignore_patterns("pipelines-*.list", *PER_PROCESS_FILES))


def for_check(project, plugin, plugin_arm32, test_scene=False, every_tier=False):
    """a copy of the test game as this check builds it: both ABI plugins named, its profiles shipping tier low alone (the mobile family's), so
    the census plays the boot scene and Arena once each; with every_tier the profile's own three tiers, each played; with test_scene also
    the project's own run of the renderer's test scene"""
    with_plugin(project, plugin, plugin_arm32)
    settings_file = project / "project.json"
    data = json.loads(settings_file.read_text(encoding="utf-8"))
    for profile in data.get("profiles", []) if not every_tier else []:
        profile.setdefault("settings", {}).setdefault("quality", {})["tiers"] = ["low"]
    if not test_scene:
        data["settings"]["build"]["shader_census"]["runs"] = []
    settings_file.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def fresh(*folders):
    """a part's own folders, emptied so that a part run again starts as the first run did"""
    for folder in folders:
        shutil.rmtree(folder, ignore_errors=True)


def build(args, label, project, out, extra, env, code=None, runtimes=None):
    """runtimes False names no --runtime: the engine finds its own Android runtimes per ABI"""
    start = begin(f"jage build: {label}")
    if runtimes is False:
        named = []
        notice_runtimes = (args.runtime, args.runtime_arm32)
    elif runtimes is None:
        named = ["--runtime", args.runtime, "--runtime", args.runtime_arm32]
        notice_runtimes = (args.runtime, args.runtime_arm32)
    else:
        named = [item for rt in runtimes for item in ("--runtime", rt)]
        notice_runtimes = tuple(runtimes)
    default_code = ["--module", args.module, "--module", args.module_arm32, "--census-module", args.census_module]
    r = run([args.jage, "build", str(project), "--platform", "android", "--out", str(out)] + named + (code if code is not None else default_code) + extra, env)
    end(f"jage build: {label}", start, f" ({stages(r.stdout) or 'no stages'})" if r.returncode == 0 else f" (exit code {r.returncode})")
    if r.returncode != 0:
        return None, f"jage build failed ({r.returncode}): {(r.stdout + r.stderr).strip()[-2000:]}"
    apks = sorted(out.glob("*.apk"))
    if len(apks) == 1:
        findings = notice_checks(notice_runtimes, apks[0])
        if findings:
            return None, "\n".join(findings)
    return (apks[0] if len(apks) == 1 else None), (r.stdout + r.stderr)


def texture_pack_findings(manifest):
    """an Android client's texture packs (manual 28, "Texture packs"): both tables in its content, each format's pack with derived blobs alone, as many in each"""
    findings = []
    paths = {c["path"] for c in manifest.get("content", [])}
    # the first listed format's table is derived.json, every other's derived-<format>.json; the default list has two
    others = sorted(p for p in paths if re.fullmatch(r"cache/textures/derived-(astc|etc2)\.json", p))
    if "cache/textures/derived.json" not in paths or len(others) != 1:
        findings.append(f"the manifest's content lacks a texture table of the default list: derived.json and one other, not {others}")
    packs = manifest.get("packs", [])
    # jage.textures-<format>, and <pack>.textures-<format> for the blobs of an encrypted pack, which must be encrypted too
    held = {"astc": [], "etc2": []}
    for c in manifest.get("content", []):
        pack = packs[c["pack"]] if 0 <= c.get("pack", -1) < len(packs) else {}
        name = pack.get("name", "")
        owner, _, form = name.rpartition(".textures-")
        if not owner or form not in held:
            continue
        held[form].append(c["path"])
        if not c["path"].startswith("cache/derived/"):
            findings.append(f"the texture pack {name} holds {c['path']}, which is no derived blob")
        if owner != "jage" and not pack.get("encrypted", False):
            findings.append(f"the texture pack {name} of an encrypted pack is not encrypted")
    if len(held["astc"]) != len(held["etc2"]):
        findings.append(f"the texture packs hold {len(held['astc'])} ASTC and {len(held['etc2'])} ETC2 blobs, not one of each per texture")
    return findings


def check(args, tools, java, sdks, apk, game_library, key=None, package=None):
    """the findings on one two-ABI APK, its badging, signature and `jage verify` output, and its library and asset counts"""
    exe = ".exe" if os.name == "nt" else ""
    min_sdk, target_sdk = sdks
    findings = []
    start = begin(f"the SDK's tools and jage verify on {apk.parent.name}/{apk.name}")
    verify = run([java, "-jar", str(tools / "lib/apksigner.jar"), "verify", "--verbose", str(apk)])
    if verify.returncode != 0 or not verify.stdout.startswith("Verifies") or not re.search(r"Verified using v[23] scheme \(APK Signature Scheme v[23]\): true", verify.stdout):
        findings.append(f"apksigner verify does not accept a scheme v2 or newer signature: {(verify.stdout + verify.stderr).strip()}")
    badging = run([str(tools / f"aapt2{exe}"), "dump", "badging", str(apk)])
    for want in (f"package: name='{package or PACKAGE}'", f"minSdkVersion:'{min_sdk}'", f"targetSdkVersion:'{target_sdk}'",
                 "launchable-activity: name='io.jage.shell.JageActivity'", "native-code: 'arm64-v8a' 'armeabi-v7a'\n"):
        if want not in badging.stdout:
            findings.append(f"aapt2 dump badging lacks {want.strip()}")
    align = run([str(tools / f"zipalign{exe}"), "-c", "-P", "16", "4", str(apk)])
    if align.returncode != 0:
        findings.append(f"zipalign -c -P 16 4 fails: {(align.stdout + align.stderr).strip()[-1000:]}")
    with zipfile.ZipFile(apk) as z, temp_dir("check-apk") as libs:
        names = z.namelist()
        so = [i for i in z.infolist() if i.filename.startswith("lib/")]
        by_abi = {abi: [] for abi in ABIS}
        for i in so:
            parts = pathlib.PurePosixPath(i.filename).parts
            if i.compress_type != zipfile.ZIP_STORED or len(parts) != 3 or parts[1] not in by_abi or not parts[2].endswith(".so"):
                findings.append(f"{i.filename} is not an uncompressed arm64-v8a or armeabi-v7a library")
                continue
            abi, lib_name = parts[1], parts[2]
            by_abi[abi].append(lib_name)
            abi_dir = pathlib.Path(libs) / abi
            abi_dir.mkdir(exist_ok=True)
            (abi_dir / lib_name).write_bytes(z.read(i))
        if sorted(by_abi["arm64-v8a"]) != sorted(by_abi["armeabi-v7a"]):
            findings.append(f"the two ABIs hold different libraries: arm64-v8a={sorted(by_abi['arm64-v8a'])}, armeabi-v7a={sorted(by_abi['armeabi-v7a'])}")
        for abi in ABIS:
            abi_dir = pathlib.Path(libs) / abi
            if not abi_dir.is_dir():
                findings.append(f"the APK holds no {abi} libraries")
                continue
            elf = run([sys.executable, "-X", "utf8", str(pathlib.Path(args.root) / "tools/ci/check_elf_alignment.py"), "--abi", abi, str(abi_dir)])
            if elf.returncode != 0:
                findings.append(f"the APK's {abi} libraries: {elf.stdout.strip()}")
            exports = [("libjage_player.so", ("ANativeActivity_onCreate", "jage_android_main", "jage_android_accepts_arguments"))]
            if game_library:
                exports.append(("libJageGame.so", ("jage_game_entry", "jage_game_exit", "JNI_OnLoad")))
            for library, wanted in exports:
                path = abi_dir / library
                symbols = run([args.readelf, "--dyn-syms", "-W", str(path)]).stdout if path.is_file() else ""
                for symbol in wanted:
                    if not re.search(r"FUNC\s+GLOBAL\s+DEFAULT\s+\d+\s+" + symbol + r"(@@\S+)?$", symbols, re.M):
                        findings.append(f"{abi}/{library} does not export {symbol}")
                if library == "libjage_player.so" and not re.search(r"FUNC\s+GLOBAL\s+DEFAULT\s+UND\s+ANativeActivity_setWindowFlags(@\S+)?$", symbols, re.M):
                    findings.append(f"{abi}/libjage_player.so does not import ANativeActivity_setWindowFlags: player.keep_screen_on cannot reach the window")
            if game_library:
                dynamic = run([args.readelf, "--dynamic", "-W", str(abi_dir / "libJageGame.so")]).stdout
                if "Library soname: [libJageGame.so]" not in dynamic:
                    findings.append(f"{abi}/libJageGame.so does not name itself libJageGame.so in DT_SONAME")
                needed = sorted(set(re.findall(r"Shared library: \[([^\]]+)\]", dynamic)) - {"libc.so", "libm.so", "libdl.so", "liblog.so"})
                if needed:
                    findings.append(f"{abi}/libJageGame.so needs libraries beyond the system's: {needed}")
                game = (abi_dir / "libJageGame.so").read_bytes()
                if OPENSSL_ABORT in game:
                    findings.append(f"{abi}/libJageGame.so holds .NET's OpenSSL shim ({OPENSSL_ABORT.decode()}): Android has no libssl, its first use ends the process")
                if b"java/security/MessageDigest" not in game:
                    findings.append(f"{abi}/libJageGame.so lacks .NET's Android cryptography (its java/security/MessageDigest), which JNI_OnLoad starts")
        dex = b"".join(z.read(n) for n in sorted(names) if re.fullmatch(r"classes\d*\.dex", n))
        for token in DOTNET_CRYPTO_CLASSES:
            if (token in dex) != bool(game_library):
                findings.append(f"the dex files {'lack' if game_library else 'hold'} {token.decode()}, which .NET's cryptography calls in a C# game's library and nothing else needs")
        if "assets/manifest.json" in names:
            findings += texture_pack_findings(json.loads(z.read("assets/manifest.json")))
        assets = sorted(n[len("assets/"):] for n in names if n.startswith("assets/"))
        index = z.read("assets/jage-assets.idx").decode().splitlines() if "assets/jage-assets.idx" in names else []
        if index != assets:
            findings.append(f"assets/jage-assets.idx lists {len(index)} paths, the APK holds {len(assets)} assets: {sorted(set(index) ^ set(assets))[:5]}")
    installed = run([args.jage, "verify", str(apk)] + (["--key", key] if key else []))
    if installed.returncode != 0 or "match the signed manifest" not in installed.stdout:
        findings.append(f"jage verify of the APK as installed: {(installed.stdout + installed.stderr).strip()[-1000:]}")
    end(f"the SDK's tools and jage verify on {apk.parent.name}/{apk.name}", start)
    return findings, badging, verify, installed, len(so), len(assets)


VALIDATION_LAYERS = [f"lib/{abi}/libVkLayer_khronos_validation.so" for abi in ABIS]


def validation_checks(args, apk, development, findings, name):
    """a development APK holds each runtime's Khronos validation layer stored on a 16 KiB boundary and its licence in the notices; a release APK neither"""
    runtime_by_layer = {
        VALIDATION_LAYERS[0]: pathlib.Path(args.runtime) / "vulkan-validation" / "libVkLayer_khronos_validation.so",
        VALIDATION_LAYERS[1]: pathlib.Path(args.runtime_arm32) / "vulkan-validation" / "libVkLayer_khronos_validation.so",
    }
    data = apk.read_bytes()
    with zipfile.ZipFile(apk) as z:
        info = {i.filename: i for i in z.infolist()}
        notices = z.read("assets/THIRD_PARTY_NOTICES.txt").decode(errors="replace") if "assets/THIRD_PARTY_NOTICES.txt" in info else ""
        layers = sorted(n for n in info if pathlib.PurePosixPath(n).name.startswith("libVkLayer"))
        if not development:
            if layers:
                findings.append(f"the {name} release APK holds a Vulkan layer: {layers}")
            if "Vulkan-ValidationLayers" in notices:
                findings.append(f"the {name} release APK names the Vulkan validation layer in its notices")
            return
        if layers != sorted(VALIDATION_LAYERS):
            findings.append(f"the {name} development APK holds {layers} instead of {sorted(VALIDATION_LAYERS)}")
            return
        for layer, runtime_layer in runtime_by_layer.items():
            entry = info[layer]
            at = entry.header_offset
            start = at + 30 + int.from_bytes(data[at + 26:at + 28], "little") + int.from_bytes(data[at + 28:at + 30], "little")
            if entry.compress_type != zipfile.ZIP_STORED or start % 16384 != 0:
                findings.append(f"the {name} development APK's {layer} is not stored on a 16 KiB boundary (offset {start}), where the Vulkan loader skips it")
            if not runtime_layer.is_file() or z.read(entry) != runtime_layer.read_bytes():
                findings.append(f"the {name} development APK's {layer} differs from the runtime's {runtime_layer}")
        if "Vulkan-ValidationLayers (Android binaries)" not in notices or "Apache License" not in notices.split("Vulkan-ValidationLayers (Android binaries)", 1)[1]:
            findings.append(f"the {name} development APK's notices lack the Vulkan-ValidationLayers licence")


PLUGIN = "libjage_testplugin.so"
PLUGIN_EXPORT = "jage_testplugin_checksum"


def with_plugin(project, plugin, plugin_arm32=None, abis=None):
    """the project names the test plugin per ABI, or custom bytes per ABI, under player.native_libraries"""
    mapping = abis if abis is not None else {
        "arm64-v8a": pathlib.Path(plugin).read_bytes(),
        "armeabi-v7a": pathlib.Path(plugin_arm32).read_bytes(),
    }
    declared = {}
    for abi, payload in mapping.items():
        lib = project / "native" / abi / PLUGIN
        lib.parent.mkdir(parents=True, exist_ok=True)
        lib.write_bytes(payload)
        declared[abi] = [f"native/{abi}/{PLUGIN}"]
    settings_file = project / "project.json"
    data = json.loads(settings_file.read_text(encoding="utf-8"))
    data.setdefault("settings", {}).setdefault("player", {})["native_libraries"] = declared
    settings_file.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def patched_plugin(plugin, machine=None, align=None):
    """a 64-bit plugin's bytes with another ELF machine or every LOAD segment's alignment changed"""
    data = bytearray(pathlib.Path(plugin).read_bytes())
    if machine is not None:
        data[18:20] = machine.to_bytes(2, "little")
    if align is not None:
        phoff, phentsize, phnum = int.from_bytes(data[32:40], "little"), int.from_bytes(data[54:56], "little"), int.from_bytes(data[56:58], "little")
        for i in range(phnum):
            at = phoff + i * phentsize
            if int.from_bytes(data[at:at + 4], "little") == 1:
                data[at + 48:at + 56] = align.to_bytes(8, "little")
    return bytes(data)


def patched_plugin32(plugin, machine=None, align=None):
    """a 32-bit plugin's bytes with another ELF machine or every LOAD segment's alignment changed"""
    data = bytearray(pathlib.Path(plugin).read_bytes())
    if machine is not None:
        data[18:20] = machine.to_bytes(2, "little")
    if align is not None:
        phoff, phentsize, phnum = int.from_bytes(data[28:32], "little"), int.from_bytes(data[42:44], "little"), int.from_bytes(data[44:46], "little")
        for i in range(phnum):
            at = phoff + i * phentsize
            if int.from_bytes(data[at:at + 4], "little") == 1:
                data[at + 28:at + 32] = align.to_bytes(4, "little")
    return bytes(data)


def plugin_checks(args, root, work, env, apk):
    """both ABIs' plugins in the APK as built, and the multi-ABI refusals: findings, log"""
    findings, log = [], ""
    with zipfile.ZipFile(apk) as z:
        for abi, src in (("arm64-v8a", args.plugin), ("armeabi-v7a", args.plugin_arm32)):
            name = f"lib/{abi}/{PLUGIN}"
            if name not in z.namelist():
                return [f"the APK lacks {name}"], log
            info = z.getinfo(name)
            if info.compress_type != zipfile.ZIP_STORED or z.read(name) != pathlib.Path(src).read_bytes():
                findings.append(f"{name} is not the {abi} plugin's bytes stored uncompressed")
    for abi, src in (("arm64-v8a", args.plugin), ("armeabi-v7a", args.plugin_arm32)):
        symbols = run([args.readelf, "--dyn-syms", "-W", src]).stdout
        if not re.search(r"FUNC\s+GLOBAL\s+DEFAULT\s+\d+\s+" + PLUGIN_EXPORT + "$", symbols, re.M):
            findings.append(f"{abi}/{PLUGIN} does not export {PLUGIN_EXPORT}")
    good64 = pathlib.Path(args.plugin).read_bytes()
    good32 = pathlib.Path(args.plugin_arm32).read_bytes()
    cases = (
        ("misaligned-arm64", {"arm64-v8a": patched_plugin(args.plugin, align=4096), "armeabi-v7a": good32}, None, None, "aligned to 4096 bytes, under the 16384"),
        ("misaligned-arm32", {"arm64-v8a": good64, "armeabi-v7a": patched_plugin32(args.plugin_arm32, align=1024)}, None, None, "aligned to 1024 bytes, under the 4096"),
        ("x86-64", {"arm64-v8a": patched_plugin(args.plugin, machine=62), "armeabi-v7a": good32}, None, None, "is built for x86-64 (x86_64), not AArch64 (arm64-v8a)"),
        ("unknown-abi", {"x86_64": good64}, None, None, "names the ABI x86_64: an Android client's ABIs are arm64-v8a and armeabi-v7a"),
        ("missing-arm32-plugin", {"arm64-v8a": good64}, None, None, "has no library for Android ABI armeabi-v7a"),
        ("missing-arm32-runtime", {"arm64-v8a": good64, "armeabi-v7a": good32}, None, [args.runtime], "no Android runtime for armeabi-v7a"),
        ("missing-arm32-module", {"arm64-v8a": good64, "armeabi-v7a": good32}, ["--module", args.module, "--census-module", args.census_module], None, "has no binary for Android ABI armeabi-v7a"),
    )
    for case, abi_map, code_override, rt_override, reason in cases:
        project, out_dir = work / f"project-plugin-{case}", work / f"out-plugin-{case}"
        try:
            copy_project(root / "tests/testgame/project", project)
            with_plugin(project, args.plugin, args.plugin_arm32, abis=abi_map)
            refused, out = build(args, f"the {case} case, refused", project, out_dir, [], env, code=code_override, runtimes=rt_override)
            log += f"{case}: {out}\n"
            if refused is not None or not out.startswith("jage build failed") or reason not in out:
                findings.append(f"the {case} case is not refused with '{reason}': {out[-500:]}")
            written = sorted(str(f.relative_to(out_dir)) for f in out_dir.rglob("*") if f.is_file()) if out_dir.exists() else []
            if written:
                findings.append(f"the refused {case} build wrote into its output folder: {written[:5]}")
        finally:
            # android.elf_alignment walks the build tree this work folder is in: no broken library stays behind
            shutil.rmtree(project, ignore_errors=True)
            shutil.rmtree(out_dir, ignore_errors=True)
    return findings, log


def xml_nodes(text):
    root = {"children": [], "attrs": ""}
    stack = [(-1, root)]
    for line in text.splitlines():
        match = re.match(r"(\s*)E: ([^ ]+)", line)
        if match:
            depth = len(match[1])
            while stack[-1][0] >= depth:
                stack.pop()
            node = {"name": match[2], "attrs": "", "children": []}
            stack[-1][1]["children"].append(node)
            stack.append((depth, node))
        elif line.lstrip().startswith("A:"):
            stack[-1][1]["attrs"] += line + "\n"
    return root


def named_child(node, element, name):
    return next((n for n in node["children"] if n["name"] == element and f'="{name}"' in n["attrs"]), None)


def kiosk_manifest(tools, apk, enabled, debug, findings, evidence):
    aapt2 = str(tools / ("aapt2.exe" if os.name == "nt" else "aapt2"))
    dump = run([aapt2, "dump", "xmltree", str(apk), "--file", "AndroidManifest.xml"])
    evidence[f"manifest-{'kiosk-debug' if debug else 'kiosk' if enabled else 'normal'}.txt"] = dump.stdout + dump.stderr
    if dump.returncode != 0:
        findings.append(f"aapt2 dump xmltree fails for {apk}: {dump.stderr}")
        return
    with zipfile.ZipFile(apk) as z:
        names = z.namelist()
        dex = z.read("classes.dex")
    if not enabled:
        for token in ("JageDeviceAdminReceiver", "JageBootReceiver", "android.app.device_admin", "android.permission.BIND_DEVICE_ADMIN",
                      "android.permission.RECEIVE_BOOT_COMPLETED", "android.intent.category.HOME", "android.intent.category.DEFAULT",
                      "android.intent.action.BOOT_COMPLETED", "android.app.action.DEVICE_ADMIN_ENABLED", "android:testOnly"):
            if token in dump.stdout or token.encode() in dex:
                findings.append(f"the ordinary APK contains kiosk-only {token}")
        if "res/xml/device_admin.xml" in names:
            findings.append("the ordinary APK contains device_admin.xml")
        if b"addFlags" in dex:
            findings.append("the ordinary APK's activity keeps the screen on (Window.addFlags) without player.keep_screen_on")
        return
    tree = xml_nodes(dump.stdout)
    manifest = next(n for n in tree["children"] if n["name"] == "manifest")
    app = next(n for n in manifest["children"] if n["name"] == "application")
    activity = named_child(app, "activity", "io.jage.shell.JageActivity")
    admin = named_child(app, "receiver", "io.jage.shell.JageDeviceAdminReceiver")
    boot = named_child(app, "receiver", "io.jage.shell.JageBootReceiver")
    if not named_child(manifest, "uses-permission", "android.permission.RECEIVE_BOOT_COMPLETED"):
        findings.append("the kiosk APK lacks RECEIVE_BOOT_COMPLETED")
    if not activity or not any(named_child(f, "action", "android.intent.action.MAIN") and
                               named_child(f, "category", "android.intent.category.HOME") and
                               named_child(f, "category", "android.intent.category.DEFAULT") for f in activity["children"] if f["name"] == "intent-filter"):
        findings.append("the kiosk activity lacks its MAIN/HOME/DEFAULT intent filter")
    if not admin or '="android.permission.BIND_DEVICE_ADMIN"' not in admin["attrs"] or not re.search(r"android:exported[^\n]*=(?:true|[^\n]*0xffffffff)", admin["attrs"]):
        findings.append("the kiosk device admin receiver lacks its binding permission or exported flag")
    if not admin or not any(named_child(f, "action", "android.app.action.DEVICE_ADMIN_ENABLED") for f in admin["children"] if f["name"] == "intent-filter"):
        findings.append("the kiosk device admin receiver lacks DEVICE_ADMIN_ENABLED")
    metadata = named_child(admin, "meta-data", "android.app.device_admin") if admin else None
    resources = run([aapt2, "dump", "resources", str(apk)])
    resource = re.search(r"resource (0x[0-9a-f]+) xml/device_admin", resources.stdout)
    if resources.returncode != 0 or not resource or not metadata or f"=@{resource[1]}" not in metadata["attrs"]:
        findings.append("the kiosk device admin meta-data does not reference xml/device_admin")
    policy = run([aapt2, "dump", "xmltree", str(apk), "--file", "res/xml/device_admin.xml"])
    evidence["device-admin.txt"] = policy.stdout + policy.stderr
    evidence["resources-kiosk.txt"] = resources.stdout + resources.stderr
    if policy.returncode != 0 or "E: device-admin" not in policy.stdout or "E: uses-policies" not in policy.stdout:
        findings.append("aapt2 cannot read the kiosk device-admin policy resource")
    if not boot or not re.search(r"android:exported[^\n]*=false", boot["attrs"]) or not any(named_child(f, "action", "android.intent.action.BOOT_COMPLETED") for f in boot["children"] if f["name"] == "intent-filter"):
        findings.append("the kiosk boot receiver lacks BOOT_COMPLETED or is exported")
    if "directBootAware" in dump.stdout or "LOCKED_BOOT_COMPLETED" in dump.stdout:
        findings.append("the kiosk must start after unlock, not in direct boot")
    test_only = bool(re.search(r"android:testOnly[^\n]*=(?:true|[^\n]*0xffffffff)", app["attrs"]))
    if test_only != debug:
        findings.append("the kiosk testOnly flag must be present only on development builds")
    for name in ("io/jage/shell/JageActivity", "io/jage/shell/JageDeviceAdminReceiver", "io/jage/shell/JageBootReceiver"):
        if f"L{name};".encode() not in dex:
            findings.append(f"the kiosk DEX lacks {name}")
    if b"addFlags" not in dex:
        findings.append("the kiosk activity does not keep the screen on (Window.addFlags): player.keep_screen_on follows player.android_kiosk")


def kiosk_builds(args, tools, project, out, env, apk):
    """the C++ test game with kiosk on, as release and development build, then off again in the same folder: findings, log, dumps"""
    findings, evidence_dumps = [], {}
    kiosk_manifest(tools, apk, False, False, findings, evidence_dumps)
    original_apk = apk.read_bytes()
    settings_file = project / "project.json"
    original_settings = settings_file.read_bytes()
    setting = run([args.jage, "edit", "app.set", "--project", str(project), "field=android_kiosk", "value=true"], env)
    if setting.returncode != 0 or json.loads(settings_file.read_text(encoding="utf-8")).get("settings", {}).get("player", {}).get("android_kiosk") is not True:
        findings.append(f"app.set did not store the boolean kiosk setting: {setting.stdout}{setting.stderr}")
    kiosk, kiosk_log = build(args, "the C++ test game as a kiosk", project, out, [], env)
    provision = f"adb -s <serial> shell dpm set-device-owner {PACKAGE}/io.jage.shell.JageDeviceAdminReceiver"
    if kiosk is None:
        findings.append(f"the kiosk build: {kiosk_log}")
    else:
        kiosk_manifest(tools, kiosk, True, False, findings, evidence_dumps)
        if provision not in kiosk_log.splitlines():
            findings.append("the kiosk build output lacks the exact device-owner provisioning command")
    debug, debug_log = build(args, "the C++ test game as a development kiosk", project, out, ["--development", "--json"], env)
    if debug is None:
        findings.append(f"the debug kiosk build: {debug_log}")
    else:
        kiosk_manifest(tools, debug, True, True, findings, evidence_dumps)
        validation_checks(args, debug, True, findings, "kiosk")
        if json.loads(debug_log).get("android_device_owner_command") != provision:
            findings.append("the JSON kiosk result lacks the device-owner provisioning command")
        # the export home of its own holds no module: the SDK and the JDK come from ANDROID_HOME and JAVA_HOME (manual 28, "Platform modules")
        found_tools = json.loads(debug_log).get("android_tools", {})
        if {k: (found_tools.get(k) or {}).get("source") for k in ("sdk", "jdk")} != {"sdk": "environment", "jdk": "environment"}:
            findings.append(f"jage build --json names android_tools {found_tools}: with an export home of its own the SDK and the JDK are the environment's")
    settings_file.write_bytes(original_settings)
    restored, restored_log = build(args, "the C++ test game with kiosk switched off again", project, out, [], env)
    if restored is None:
        findings.append(f"the build with kiosk switched off: {restored_log}")
    else:
        kiosk_manifest(tools, restored, False, False, findings, evidence_dumps)
        if restored.read_bytes() != original_apk:
            findings.append("switching kiosk off in the same output folder does not restore the original APK bytes")
        if "set-device-owner" in restored_log:
            findings.append("the ordinary build reports a device-owner command")
        for source in ("io/jage/shell/JageDeviceAdminReceiver.java", "io/jage/shell/JageBootReceiver.java"):
            if (out / "apk-work/java" / source).exists():
                findings.append(f"switching kiosk off left generated source {source}")
    return findings, kiosk_log + "\n" + debug_log + "\n" + restored_log, evidence_dumps


AR_MANIFEST = ('"com.google.ar.core" (Raw: "com.google.ar.core")', '"com.google.ar.core.min_apk_version"', "E: queries", '"com.android.vending"',
               '"com.google.android.play.core.install.BIND_INSTALL_SERVICE"', '"com.google.ar.core.InstallActivity"', '"android.permission.CAMERA"')
AR_DEX = (b"Lcom/google/ar/core/InstallActivity;", b"Lcom/google/ar/core/R$layout;", b"Lcom/google/ar/core/ArCoreApk;", b"jagePermission", b"jageDisplay")


def speech_checks(tools, apk, enabled, findings, name):
    """JageCallback in every classes.dex; player.speech: JageSpeech in classes.dex and the TTS_SERVICE query in the manifest, or neither"""
    aapt2 = str(tools / ("aapt2.exe" if os.name == "nt" else "aapt2"))
    dump = run([aapt2, "dump", "xmltree", "--file", "AndroidManifest.xml", str(apk)])
    with zipfile.ZipFile(apk) as z:
        dex = z.read("classes.dex")
    if b"Lio/jage/shell/JageCallback;" not in dex:
        findings.append(f"the {name} APK's classes.dex lacks JageCallback, the shell class every APK carries (manual 04, \"Java callbacks\")")
    tokens = [("manifest", "android.intent.action.TTS_SERVICE" in dump.stdout), ("classes.dex", b"Lio/jage/shell/JageSpeech;" in dex)]
    for where, present in tokens:
        if present != enabled:
            findings.append(f"the {name} APK's {where} {'lacks' if enabled else 'contains'} the speech shell (player.speech {'true' if enabled else 'false'})")
    if enabled and dump.stdout.count("E: queries") != 1:
        findings.append(f"the {name} APK's manifest has {dump.stdout.count('E: queries')} queries elements, one expected")


def share_checks(tools, apk, package, enabled, findings, name):
    """player.share: JageShare and its provider in classes.dex, the storage permission up to API 28 and the provider in the manifest, or none"""
    aapt2 = str(tools / ("aapt2.exe" if os.name == "nt" else "aapt2"))
    dump = run([aapt2, "dump", "xmltree", "--file", "AndroidManifest.xml", str(apk)]).stdout
    with zipfile.ZipFile(apk) as z:
        dex = z.read("classes.dex")
    lines = dump.splitlines()
    at = next((i for i, line in enumerate(lines) if '"android.permission.WRITE_EXTERNAL_STORAGE"' in line), None)
    permission = at is not None and at + 1 < len(lines) and "maxSdkVersion" in lines[at + 1] and re.search(r"=(?:28|\(type 0x10\)0x1c)\b", lines[at + 1]) is not None
    tokens = [("classes.dex JageShare", b"Lio/jage/shell/JageShare;" in dex), ("classes.dex JageShareProvider", b"Lio/jage/shell/JageShareProvider;" in dex),
              ("manifest storage permission up to API 28", permission), ("manifest provider", f'"{package}.jageshare"' in dump)]
    for where, present in tokens:
        if present != enabled:
            findings.append(f"the {name} APK's {where} is {'missing' if enabled else 'present'} (player.share {'true' if enabled else 'false'})")


def haptics_checks(tools, apk, enabled, findings, name):
    """player.haptics: JageHaptics in classes.dex and the VIBRATE permission in the manifest, or neither"""
    aapt2 = str(tools / ("aapt2.exe" if os.name == "nt" else "aapt2"))
    dump = run([aapt2, "dump", "xmltree", "--file", "AndroidManifest.xml", str(apk)]).stdout
    with zipfile.ZipFile(apk) as z:
        dex = z.read("classes.dex")
    tokens = [("classes.dex JageHaptics", b"Lio/jage/shell/JageHaptics;" in dex), ("manifest VIBRATE permission", '"android.permission.VIBRATE"' in dump)]
    for where, present in tokens:
        if present != enabled:
            findings.append(f"the {name} APK's {where} is {'missing' if enabled else 'present'} (player.haptics {'true' if enabled else 'false'})")


def ar_checks(tools, apk, enabled, findings, evidence, name):
    """ARCore's entries in an AR app's APK, or none of them in an APK without player.android_ar"""
    aapt2 = str(tools / ("aapt2.exe" if os.name == "nt" else "aapt2"))
    dump = run([aapt2, "dump", "xmltree", "--file", "AndroidManifest.xml", str(apk)])
    badging = run([aapt2, "dump", "badging", str(apk)]).stdout
    evidence[f"manifest-{name}.txt"] = dump.stdout + dump.stderr
    with zipfile.ZipFile(apk) as z:
        names = z.namelist()
        dex = z.read("classes.dex") if "classes.dex" in names else b""
        notices = z.read("assets/THIRD_PARTY_NOTICES.txt").decode(errors="replace") if "assets/THIRD_PARTY_NOTICES.txt" in names else ""
    libraries = [f"lib/{abi}/{library}" for abi in ABIS for library in ("libarcore_sdk_c.so", "libarcore_sdk_jni.so")]
    if not enabled:
        for token in AR_MANIFEST + ("android.hardware.camera.ar",):
            if token in dump.stdout:
                findings.append(f"the {name} APK's manifest contains AR-only {token}")
        for token in AR_DEX + (b"Lcom/google/ar/core/", b"requestPermissions"):
            if token in dex:
                findings.append(f"the {name} APK's classes.dex contains AR-only {token.decode()}")
        for library in libraries:
            if library in names:
                findings.append(f"the {name} APK contains {library}")
        if "ARCore SDK for Android" in notices or "\nOn screen: " in notices:
            findings.append(f"the {name} APK's notices name the ARCore SDK or a sentence for the credits page")
        return
    for want in ("uses-permission: name='android.permission.CAMERA'", "uses-feature: name='android.hardware.camera.ar'"):
        if want not in badging:
            findings.append(f"the {name} APK's aapt2 dump badging lacks ARCore's {want}")
    for want in AR_MANIFEST + ('"required" (Raw: "required")',):
        if want not in dump.stdout:
            findings.append(f"the {name} APK's manifest (aapt2 dump xmltree) lacks ARCore's {want}")
    for library in libraries:
        if library not in names:
            findings.append(f"the {name} APK lacks {library}")
    for token in AR_DEX + (b"Lio/jage/shell/JageActivity;",):
        if token not in dex:
            findings.append(f"the {name} APK's classes.dex lacks {token.decode()}")
    if "ARCore SDK for Android" not in notices or "ARCore Additional Terms of Service" not in notices:
        findings.append(f"the {name} APK's assets/THIRD_PARTY_NOTICES.txt lacks the ARCore SDK's licence")
    if "\nOn screen: This application runs on Google Play Services for AR (ARCore)" not in notices:
        findings.append(f"the {name} APK's notices lack the sentence the credits page shows for ARCore")


def ar_kiosk_build(args, tools, java, sdks, root, work, env):
    """the C++ test game as an AR kiosk: the common rules, the kiosk checks and the AR checks on one APK"""
    findings, evidence = [], {}
    project = work / "project-ar-kiosk"
    fresh(project, work / "out-ar-kiosk")
    copy_project(root / "tests/testgame/project", project)
    for_check(project, args.plugin, args.plugin_arm32)
    seed_shaders(work, project)
    for field, value in (("android_kiosk", "true"), ("android_ar", '"required"'), ("speech", "true"), ("share", "true"), ("haptics", "true")):
        setting = run([args.jage, "edit", "app.set", "--project", str(project), f"field={field}", f"value={value}"], env)
        if setting.returncode != 0:
            findings.append(f"app.set {field}: {setting.stdout}{setting.stderr}")
    apk, log = build(args, "the C++ test game as an AR kiosk", project, work / "out-ar-kiosk", [], env)
    if apk is None:
        return findings + [f"the AR kiosk build: {log}"], log, evidence, ""
    found, _, _, _, so_count, asset_count = check(args, tools, java, sdks, apk, False)
    findings += [f"AR kiosk: {f}" for f in found]
    kiosk_manifest(tools, apk, True, False, findings, evidence)
    ar_checks(tools, apk, True, findings, evidence, "ar-kiosk")
    speech_checks(tools, apk, True, findings, "ar-kiosk")
    share_checks(tools, apk, test_game_package(root), True, findings, "ar-kiosk")
    haptics_checks(tools, apk, True, findings, "ar-kiosk")
    with zipfile.ZipFile(apk) as z:
        if b"setPermissionGrantState" not in z.read("classes.dex"):
            findings.append("the AR kiosk's classes.dex lacks the owner's camera grant (setPermissionGrantState)")
    return findings, log, evidence, f"the AR kiosk's {apk.name}, {apk.stat().st_size} bytes, {so_count} libraries, {asset_count} assets"


def csharp_game(args, root, work, env, sdks, tools, java):
    """the C# test game alone, built twice, each compiling both ABIs' libraries with NativeAOT into an empty cache of its own: findings, summary, log"""
    findings, log, apks = [], "", []
    # a runtime of an engine whose C# compiled for a linux-bionic identifier: refused, as its cryptography would end the process on a device
    old_runtime = work / "runtime-bionic-arm64"
    fresh(work / "project-cs-bionic", work / "out-cs-bionic", work / "native-cs-bionic", old_runtime)
    copy_project(root / "tests/testgame/project", work / "project-cs-bionic")
    for_check(work / "project-cs-bionic", args.plugin, args.plugin_arm32)
    shutil.copytree(args.runtime, old_runtime)
    data = json.loads((old_runtime / "runtime.json").read_text(encoding="utf-8"))
    data["aot"]["rid"] = "linux-bionic-arm64"
    (old_runtime / "runtime.json").write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    apk, out = build(args, "the C# test game for a runtime of a linux-bionic identifier", work / "project-cs-bionic", work / "out-cs-bionic", [],
                     dict(env, JAGE_NATIVE_CACHE=str(work / "native-cs-bionic")), ["--assembly", args.assembly], runtimes=[str(old_runtime), args.runtime_arm32])
    if apk is not None or "compiles C# for linux-bionic-arm64" not in out or "Android has no libssl" not in out:
        findings.append(f"a runtime whose C# compiles for linux-bionic-arm64 was not refused with the reason: {out[-600:]}")
    if sorted((work / "out-cs-bionic").glob("*.apk")):
        findings.append("the refused build for a linux-bionic runtime left an APK")
    for p in ("cs-a", "cs-b"):
        cache = work / f"native-{p}"
        fresh(work / f"project-{p}", work / f"out-{p}", cache)
        copy_project(root / "tests/testgame/project", work / f"project-{p}")
        for_check(work / f"project-{p}", args.plugin, args.plugin_arm32)
        seed_shaders(work, work / f"project-{p}")
        apk, out = build(args, f"the C# test game ({p}), NativeAOT into an empty cache", work / f"project-{p}", work / f"out-{p}", [], dict(env, JAGE_NATIVE_CACHE=str(cache)), ["--assembly", args.assembly])
        log += out + "\n"
        if apk is None:
            return [f"the C# test game's build {p}: {out}"], "", log
        apks.append((apk, sorted(cache.glob("*/JageGame.so"))))
    (apk, libs), (twin, libs_b) = apks
    found, _, _, installed, so_count, asset_count = check(args, tools, java, sdks, apk, True)
    findings += [f"C# test game: {f}" for f in found]
    log += installed.stdout + installed.stderr
    if len(libs) != 2 or len(libs_b) != 2:
        return findings + [f"the two NativeAOT caches hold {len(libs)} and {len(libs_b)} libraries, two each (arm64-v8a and armeabi-v7a) expected"], "", log
    for a_lib, b_lib in zip(libs, libs_b):
        if a_lib.read_bytes() != b_lib.read_bytes():
            findings.append(f"two NativeAOT compiles of the same game differ: {a_lib} and {b_lib}")
    if apk.read_bytes() != twin.read_bytes():
        findings.append(f"two builds of the C# test game with the same key differ: {apk} and {twin}")
    summary = f"the C# test game's {apk.name}, {apk.stat().st_size} bytes, {so_count} libraries, {asset_count} assets, two NativeAOT libraries ({libs[0].stat().st_size} and {libs[1].stat().st_size} bytes) compiled twice to the same bytes"
    return findings, summary, log


# test material, never a real key: a fixed seed and its Ed25519 public key (jage build names the public key of the seed it signs with)
TEST_RELEASE_SEED = "5e" * 32
TEST_RELEASE_PUBLIC_KEY = "8146640f02493af4fbc54fe33388e75dc2c937ae0b7727cc2b2afb1b75199a3e"


def keystore_builds(args, root, work, env, signing, sdks, tools, java):
    """a product keystore refused without --release, accepted with it, whose key goes into the players of both ABIs: findings, summary, log"""
    project = work / "project-keystore"
    stale = [work / "stale-arm64", work / "stale-arm32"]
    fresh(project, work / "out-keystore-refused", work / "out-keystore", *stale, work / "out-stale")
    copy_project(root / "tests/testgame/project", project)
    for_check(project, args.plugin, args.plugin_arm32, every_tier=True)
    seed_shaders(work, project)
    findings, log = [], ""
    apk, out = build(args, "a product keystore on development-keyed content", project, work / "out-keystore-refused", signing, env)
    log += out + "\n"
    if apk is not None or "--keystore signs a product APK" not in out or (work / "out-keystore-refused").exists():
        findings.append(f"a keystore build without --release was not refused: {out[-600:]}")
    for source, dest in zip((args.runtime, args.runtime_arm32), stale):
        dest.mkdir()
        record = json.loads((pathlib.Path(source) / "runtime.json").read_text(encoding="utf-8"))
        record["manifest_key"] = TEST_RELEASE_PUBLIC_KEY
        (dest / "runtime.json").write_text(json.dumps(record) + "\n", encoding="utf-8")
        shutil.copyfile(pathlib.Path(source) / "libjage_player.so", dest / "libjage_player.so")
    apk, out = build(args, "a reconfigured runtime with an old player", project, work / "out-stale", signing + ["--release"],
                     dict(env, JAGE_BUILD_SIGNING_KEY=TEST_RELEASE_SEED), runtimes=[str(rt) for rt in stale])
    log += out + "\n"
    if apk is not None or "manifest_key" not in out or (work / "out-stale").exists():
        findings.append(f"a mismatched player was not refused before packaging: {out[-600:]}")
    apk, out = build(args, "a product keystore on release-keyed content", project, work / "out-keystore", signing + ["--release", "--json"], dict(env, JAGE_BUILD_SIGNING_KEY=TEST_RELEASE_SEED))
    log += out + "\n"
    if apk is None:
        return findings + [f"the release-keyed keystore build: {out}"], "", log
    report = json.loads(out[out.index("{"):out.rindex("}") + 1])
    if report.get("release_key") != TEST_RELEASE_PUBLIC_KEY:
        findings.append(f"the release-keyed keystore build names the release key {report.get('release_key')}, not the one given")
    if report.get("signing") != "release" or report.get("app_signing") != "release":
        findings.append(f"the release-keyed keystore build reports signing {report.get('signing')}, app_signing {report.get('app_signing')}; release and release expected")
    found, _, _, installed, _, _ = check(args, tools, java, sdks, apk, False, TEST_RELEASE_PUBLIC_KEY)
    findings += [f"the release-keyed APK: {f}" for f in found]
    log += installed.stdout + installed.stderr
    certificate = run([java, "-jar", str(tools / "lib/apksigner.jar"), "verify", "--print-certs", str(apk)])
    if not re.search(r"Signer #1 certificate SHA-256 digest: \w+", certificate.stdout):
        findings.append(f"the release-keyed APK names no signer: {certificate.stdout + certificate.stderr}")
    return findings, f"the keystore refused on development-keyed content and signing the release-keyed {apk.name}", log


JAVA_PARTS = {"sources": ["android"], "libraries": ["android/libs/testlib.jar"], "resources": "android/res", "manifest_top": "android/manifest-top.xml",
              "manifest_application": "android/manifest-application.xml", "manifest_activity": "android/manifest-activity.xml",
              "activity_attributes": {"android:showWhenLocked": "true"}}
JAVA_MANIFEST = ('"com.silentfuture.testgame.TestAdmin"', '"com.silentfuture.testgame.TestReceiver"', '"com.silentfuture.testgame.TestJob"',
                 '"com.silentfuture.testgame.TestHome"', '"android.permission.INTERNET"', '"android.permission.ACCESS_NETWORK_STATE"',
                 '"com.silentfuture.testgame.UPDATES"', '"android.intent.action.TTS_SERVICE"', '"android.intent.action.MY_PACKAGE_REPLACED"',
                 '"android.permission.BIND_JOB_SERVICE"', '"com.silentfuture.testgame.name"', '"com.silentfuture.testgame.shell"')
JAVA_DEX = (b"Lcom/silentfuture/testgame/JavaSmoke;", b"Lcom/silentfuture/testgame/JavaSmoke$Listener;", b"Lcom/silentfuture/testgame/TestReceiver;",
            b"Lcom/silentfuture/testgame/TestJob;", b"Lcom/silentfuture/testgame/TestHome;", b"Lcom/silentfuture/testgame/TestAdmin;",
            b"Lcom/silentfuture/testlib/TestLibrary;", b"Lcom/silentfuture/testlib/Bulk33;", b"Lcom/silentfuture/testgame/R$string;",
            b"Lcom/silentfuture/testgame/R$xml;")
BULK_CLASSES, BULK_METHODS = 34, 2000
# the project's own package, its Java package as well, so JavaSmoke reaches the app's R class without naming a package
JAVA_PACKAGE = "com.silentfuture.testgame"


def test_library(root, work, jar):
    """the class jar of the test game's project Java: TestLibrary and generated classes with more methods than one dex file holds, zipped with fixed dates"""
    exe = ".exe" if os.name == "nt" else ""
    src, classes = work / "testlib-src", work / "testlib-classes"
    shutil.copytree(root / "tests/testgame/android-java-library", src)
    for c in range(BULK_CLASSES):
        body = "".join(f"    public static int m{k}() {{ return {c * BULK_METHODS + k}; }}\n" for k in range(BULK_METHODS))
        (src / f"com/silentfuture/testlib/Bulk{c}.java").write_text(f"package com.silentfuture.testlib;\npublic final class Bulk{c} {{\n{body}}}\n", encoding="utf-8")
    classes.mkdir()
    javac = run([str(pathlib.Path(os.environ["JAVA_HOME"]) / "bin" / f"javac{exe}"), "--release", "11", "-encoding", "UTF-8", "-implicit:none", "-d", str(classes)] + sorted(str(f) for f in src.rglob("*.java")))
    if javac.returncode != 0:
        return f"javac of the test library: {(javac.stdout + javac.stderr)[-1000:]}"
    jar.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(jar, "w", zipfile.ZIP_DEFLATED) as z:
        for f in sorted(classes.rglob("*.class")):
            z.writestr(zipfile.ZipInfo(f.relative_to(classes).as_posix(), (1981, 1, 1, 0, 0, 0)), f.read_bytes())
    return ""


def with_java(project, root, jar, parts):
    """the test game's project Java in project/android, player.android_java naming it and the package of JavaSmoke's R class; parts None
    removes both keys, {} leaves the package to the bundle identifier as the ordinary build does"""
    if not (project / "android").exists():
        shutil.copytree(root / "tests/testgame/android-java", project / "android")
        (project / "android/libs").mkdir()
        shutil.copyfile(jar, project / "android/libs/testlib.jar")
    settings_file = project / "project.json"
    data = json.loads(settings_file.read_text(encoding="utf-8"))
    player = data.setdefault("settings", {}).setdefault("player", {})
    if parts is None:
        player.pop("android_java", None)
    else:
        player["android_java"] = parts
    if parts:
        player["android_package"] = JAVA_PACKAGE
    else:
        player.pop("android_package", None)
    settings_file.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def java_checks(tools, apk, findings, evidence):
    """the project's parts in the built APK: the manifest entries at their places, the policy resource, every class in a dex file, two dex files in order"""
    aapt2 = str(tools / ("aapt2.exe" if os.name == "nt" else "aapt2"))
    dump = run([aapt2, "dump", "xmltree", str(apk), "--file", "AndroidManifest.xml"])
    evidence["manifest-java.txt"] = dump.stdout + dump.stderr
    for want in JAVA_MANIFEST:
        if want not in dump.stdout:
            findings.append(f"project Java: the manifest (aapt2 dump xmltree) lacks {want}")
    tree = xml_nodes(dump.stdout)
    manifest = next((n for n in tree["children"] if n["name"] == "manifest"), {"children": []})
    app = next((n for n in manifest["children"] if n["name"] == "application"), {"children": []})
    shell = named_child(app, "activity", "io.jage.shell.JageActivity")
    restricted = "android.window.PROPERTY_COMPAT_ALLOW_RESTRICTED_RESIZABILITY"
    if not shell or not re.search(r"android:showWhenLocked[^\n]*=(?:true|[^\n]*0xffffffff)", shell["attrs"]):
        findings.append("project Java: the shell's activity lacks android:showWhenLocked")
    if not shell or not named_child(shell, "property", restricted) or not named_child(shell, "meta-data", "com.silentfuture.testgame.shell") or not named_child(shell, "meta-data", "android.app.lib_name"):
        findings.append(f"project Java: the shell's activity lacks its {restricted} property, the project's meta-data or the engine's lib_name")
    if not named_child(app, "property", restricted) or not any(n["name"] == "queries" for n in manifest["children"]):
        findings.append(f"project Java: the application lacks the {restricted} property or the manifest its queries")
    admin = named_child(app, "receiver", "com.silentfuture.testgame.TestAdmin")
    resources = run([aapt2, "dump", "resources", str(apk)])
    evidence["resources-java.txt"] = resources.stdout + resources.stderr
    resource = re.search(r"resource (0x[0-9a-f]+) xml/testgame_device_admin", resources.stdout)
    metadata = named_child(admin, "meta-data", "android.app.device_admin") if admin else None
    if not resource or not metadata or f"=@{resource[1]}" not in metadata["attrs"]:
        findings.append("project Java: TestAdmin's meta-data does not reference the project's xml/testgame_device_admin")
    policy = run([aapt2, "dump", "xmltree", str(apk), "--file", "res/xml/testgame_device_admin.xml"])
    if policy.returncode != 0 or "E: support-transfer-ownership" not in policy.stdout:
        findings.append("project Java: aapt2 cannot read the project's policy resource with support-transfer-ownership")
    with zipfile.ZipFile(apk) as z:
        names = z.namelist()
        dex_names = [n for n in names if re.fullmatch(r"classes\d*\.dex", n)]
        dex = b"".join(z.read(n) for n in dex_names)
        first = z.read("classes.dex") if "classes.dex" in names else b""
    numbered = ["classes.dex"] + [f"classes{n}.dex" for n in range(2, len(dex_names) + 1)]
    if len(dex_names) < 2 or dex_names != numbered or names[1:1 + len(dex_names)] != dex_names:
        findings.append(f"project Java: the APK holds the dex files {dex_names} at {[names.index(n) for n in dex_names]}, not classes.dex, classes2.dex and on by number after the manifest")
    for token in JAVA_DEX:
        if token not in dex:
            findings.append(f"project Java: no dex file holds {token.decode()}")
    if b"Lio/jage/shell/JageActivity;" not in first:
        findings.append("project Java: classes.dex lacks the shell's JageActivity")


def project_java_builds(args, tools, java, sdks, root, work, env, apk):
    """player.android_java: the test game with the kinds of parts a kit package carries, built twice into two folders and compared; in the first
    twin's output folder the key {} gives the ordinary APK's entries outside assets/; a source of the shell's package is refused"""
    findings, evidence, log = [], {}, ""
    jar = work / "testlib/testlib.jar"
    fresh(work / "testlib", work / "testlib-src", work / "testlib-classes")
    made = test_library(root, work, jar)
    if made:
        return [made], log, evidence, ""
    built = []
    fresh(work / "project-java-a", work / "project-java-b", work / "out-java-a", work / "out-java-b", work / "project-java-refused", work / "out-java-refused")
    for p in ("a", "b"):
        project = work / f"project-java-{p}"
        copy_project(root / "tests/testgame/project", project)
        for_check(project, args.plugin, args.plugin_arm32)
        seed_shaders(work, project)
        with_java(project, root, jar, JAVA_PARTS)
        one, out = build(args, f"the C++ test game with project Java ({p})", project, work / f"out-java-{p}", ["--json"], env)
        log += out + "\n"
        if one is None:
            return findings + [f"project Java build ({p}): {out}"], log, evidence, ""
        built.append(one)
        report = json.loads(out[out.index("{"):out.rindex("}") + 1]).get("android_java", {})
        with zipfile.ZipFile(one) as z:
            dex_count = sum(1 for n in z.namelist() if re.fullmatch(r"classes\d*\.dex", n))
        if report != {"sources": 5, "libraries": 1, "resources": 2, "manifest_fragments": 3, "activity_attributes": 1, "dex_files": dex_count}:
            findings.append(f"project Java: jage build --json reports android_java {report} for an APK of {dex_count} dex files")
    if built[0].read_bytes() != built[1].read_bytes():
        findings.append(f"project Java: two builds of the same input with the same key differ: {built[0]} and {built[1]}")
    found, _, _, _, so_count, asset_count = check(args, tools, java, sdks, built[0], False, package=JAVA_PACKAGE)
    findings += [f"project Java: {f}" for f in found]
    java_checks(tools, built[0], findings, evidence)
    with zipfile.ZipFile(built[0]) as z:
        dex_count = sum(1 for n in z.namelist() if re.fullmatch(r"classes\d*\.dex", n))
    summary = f"the project-Java {built[0].name}, {built[0].stat().st_size} bytes, {dex_count} dex files, {so_count} libraries, {asset_count} assets"
    # the first twin's output folder with {}: every entry outside assets/ is the ordinary APK's, so the project's classes, resources and
    # further dex files are gone (project.json itself is content, packed as it is, so assets/ differ by the key's text)
    def outside_assets(path):
        with zipfile.ZipFile(path) as z:
            return {n: z.read(n) for n in z.namelist() if not n.startswith("assets/")}
    with_java(work / "project-java-a", root, jar, {})
    again, out = build(args, "the C++ test game with player.android_java {}", work / "project-java-a", work / "out-java-a", [], env)
    log += out + "\n"
    if again is None:
        findings.append(f"project Java {{}}: {out}")
    elif outside_assets(again) != outside_assets(apk):
        findings.append("project Java: player.android_java {} in the output folder of a project-Java build gives other manifest, dex, resource or library entries than the ordinary APK")
    # a source of the shell's package is refused before anything is written
    project, out_dir = work / "project-java-refused", work / "out-java-refused"
    copy_project(root / "tests/testgame/project", project)
    for_check(project, args.plugin, args.plugin_arm32)
    with_java(project, root, jar, JAVA_PARTS)
    (project / "android/io/jage/shell").mkdir(parents=True)
    (project / "android/io/jage/shell/JageActivity.java").write_text("package io.jage.shell;\nclass JageActivity {}\n", encoding="utf-8")
    refused, out = build(args, "project Java with a source of the shell's package, refused", project, out_dir, [], env)
    log += f"refused: {out}\n"
    reason = "android/io/jage/shell/JageActivity.java is in the package io.jage.shell, the engine's shell"
    if refused is not None or not out.startswith("jage build failed") or reason not in out:
        findings.append(f"project Java: a source of the shell's package is not refused naming '{reason}': {out[-800:]}")
    written = sorted(str(f.relative_to(out_dir)) for f in out_dir.rglob("*") if f.is_file()) if out_dir.exists() else []
    if written:
        findings.append(f"project Java: the refused build wrote into its output folder: {written[:5]}")
    return findings, log, evidence, summary


def work_folder(work, environ):
    """--work as an absolute path, or android-apk-<its build folder's name> under JAGE_TEST_TEMP_ROOT when that names an absolute folder"""
    work = pathlib.Path(work).resolve()
    root = environ.get("JAGE_TEST_TEMP_ROOT", "")
    if not root or not pathlib.Path(root).is_absolute():
        return work
    return pathlib.Path(root) / f"android-apk-{work.parent.name}"


def self_test():
    work = pathlib.Path("/w/build/android-arm64/android-apk").resolve()
    scratch = pathlib.Path("/scratch").resolve()
    assert work_folder(work, {}) == work
    assert work_folder(work, {"JAGE_TEST_TEMP_ROOT": ""}) == work
    assert work_folder(work, {"JAGE_TEST_TEMP_ROOT": "scratch"}) == work
    assert work_folder(work, {"JAGE_TEST_TEMP_ROOT": str(scratch)}) == scratch / "android-apk-android-arm64"
    assert work_folder(work.parent.parent / "android-arm32/android-apk", {"JAGE_TEST_TEMP_ROOT": str(scratch)}) == scratch / "android-apk-android-arm32"
    print("check_apk: self-test passed")
    return 0


class Context:
    """what every part reads: the arguments, the SDK's tools, the JDK, the work folder, the environment and the SDK levels"""

    def __init__(self, args, tools, java, work, env, sdks):
        self.args, self.tools, self.java, self.work, self.env, self.sdks = args, tools, java, work, env, sdks
        self.root = pathlib.Path(args.root)
        self.keystore = work / "keys/debug.keystore"
        self.signing = ["--keystore", str(self.keystore), "--key-alias", "androiddebugkey", "--keystore-pass-env", "JAGE_APK_TEST_PASSWORD"]


def built_apk(c):
    """the C++ APK of the part cpp, which every other part needs (ctest fixture jage_android_apk)"""
    apks = sorted((c.work / "out-a").glob("*.apk"))
    if len(apks) != 1 or not (c.work / "project-a" / SHADER_CACHE).is_dir() or not c.keystore.is_file():
        return None
    return apks[0]


def part_cpp(c):
    """the C++ test game's two-ABI APK (a), built into an empty shader cache, by every rule, its plugins and the multi-ABI refusals"""
    c.work.mkdir(parents=True)
    copy_project(c.root / "tests/testgame/project", c.work / "project-a")
    for_check(c.work / "project-a", c.args.plugin, c.args.plugin_arm32)
    apk, log = build(c.args, "the C++ test game (a)", c.work / "project-a", c.work / "out-a", [], c.env)
    if apk is None:
        return [log], "", {}
    findings, badging, verify, installed, so_count, asset_count = check(c.args, c.tools, c.java, c.sdks, apk, False)
    if not c.keystore.is_file():
        findings.append("the debug key was not created at JAGE_ANDROID_DEBUG_KEYSTORE")
    if (c.work / "out-a" / "debug.keystore").exists():
        findings.append("out-a contains a debug.keystore")
    evidence = {"aapt2-dump-badging.txt": badging.stdout, "apksigner-verify-verbose.txt": verify.stdout + verify.stderr, "jage-build.txt": log,
                "jage-verify-apk.txt": installed.stdout + installed.stderr}
    kiosk_manifest(c.tools, apk, False, False, findings, evidence)
    ar_checks(c.tools, apk, False, findings, evidence, "ordinary")
    speech_checks(c.tools, apk, False, findings, "ordinary")
    share_checks(c.tools, apk, test_game_package(c.root), False, findings, "ordinary")
    haptics_checks(c.tools, apk, False, findings, "ordinary")
    validation_checks(c.args, apk, False, findings, "ordinary")
    findings += gles_pack_checks(apk, log)
    findings += shared_census_findings(c.work / "project-a")
    found, variant_logs = gles_variants(c)
    findings += found
    found, plugin_log = plugin_checks(c.args, c.root, c.work, c.env, apk)
    findings += found
    evidence["jage-build-plugin-refusals.txt"] = plugin_log
    evidence.update(variant_logs)
    return findings, (f"{apk.name}, {apk.stat().st_size} bytes, {so_count} libraries, {asset_count} assets: apksigner, aapt2, zipalign, ELF alignment, exports, index, "
                      "jage verify as installed, no kiosk, AR or validation layer in the ordinary APK, both ABIs' plugins packed and multi-ABI refusals"), evidence


def twin(c, half):
    """a twin build (b) that compiles one half of (a)'s shader keys cold and takes the other from (a): the same APK bytes and the same
    debug certificate as (a); the two twins together compile every shader of the Android pack a second time, each half in its own part"""
    apk = built_apk(c)
    project, out = c.work / f"project-b-{half}", c.work / f"out-b-{half}"
    fresh(project, out)
    copy_project(c.root / "tests/testgame/project", project)
    for_check(project, c.args.plugin, c.args.plugin_arm32)
    seed_shaders(c.work, project, cold=half)
    keys = sorted(f.name for f in (c.work / "project-a" / SHADER_CACHE).glob("*.bin"))
    cold = [k for k in keys if fnmatch.fnmatch(k, KEY_HALVES[half])]
    seeded = sorted(f.name for f in (project / SHADER_CACHE).glob("*.bin"))
    findings = []
    unsplit = sorted(k for k in keys if not re.fullmatch(r"[0-9a-f]{16}\.bin", k))
    if unsplit:
        findings.append(f"(a)'s shader cache holds {len(unsplit)} entries that are no <16-hex key>.bin, so no twin compiles them cold: {unsplit[:5]}")
    if not cold or seeded != sorted(set(keys) - set(cold)):
        findings.append(f"the {half} twin's cache does not hold exactly the other half of (a)'s {len(keys)} keys: {len(seeded)} seeded, {len(cold)} left to compile")
    built, log = build(c.args, f"the C++ test game (b), its {half} shader keys compiled cold", project, out, [], c.env)
    if built is None:
        return findings + [f"the {half} twin build: {log}"], "", {}
    missing = [k for k in cold if not (project / SHADER_CACHE / k).is_file()]
    if missing:
        findings.append(f"the {half} twin did not compile {len(missing)} of its {len(cold)} cold keys: {missing[:5]}")
    if built.read_bytes() != apk.read_bytes():
        findings.append(f"two builds of the same input with the same key differ: {apk} and {built}")
    if (out / "debug.keystore").exists():
        findings.append(f"{out.name} contains a debug.keystore")
    certificates = []
    for one in (apk, built):
        certificate = run([c.java, "-jar", str(c.tools / "lib/apksigner.jar"), "verify", "--print-certs", str(one)])
        digest = re.findall(r"Signer #1 certificate SHA-256 digest: (\w+)", certificate.stdout)
        if certificate.returncode != 0 or len(digest) != 1:
            findings.append(f"cannot read the signing certificate of {one}: {certificate.stdout + certificate.stderr}")
        certificates.append(digest)
    if not certificates[0] or certificates[0] != certificates[1]:
        findings.append("the two output folders use different debug signing certificates")
    return findings, (f"the {half} twin compiled {len(cold)} of the {len(keys)} shader keys cold and gives the same APK bytes as (a) with one debug "
                      "certificate and no output-folder keystore"), {f"jage-build-b-{half}.txt": log}


def part_twin_even(c):
    return twin(c, "even")


def part_twin_odd(c):
    return twin(c, "odd")


def part_kiosk(c):
    """kiosk on, as release and development build, and off again, on a copy of (a) in an output folder of its own"""
    apk = built_apk(c)
    project, out = c.work / "project-kiosk", c.work / "out-kiosk"
    fresh(project, out)
    copy_project(c.root / "tests/testgame/project", project)
    for_check(project, c.args.plugin, c.args.plugin_arm32)
    seed_shaders(c.work, project)
    base, log = build(c.args, "the C++ test game for the kiosk builds", project, out, [], c.env)
    if base is None:
        return [f"the build before the kiosk builds: {log}"], "", {}
    findings = [] if base.read_bytes() == apk.read_bytes() else [f"the build before the kiosk builds differs from (a): {base} and {apk}"]
    found, kiosk_log, evidence = kiosk_builds(c.args, c.tools, project, out, c.env, base)
    evidence["kiosk-builds.txt"] = kiosk_log
    return findings + found, "kiosk manifest, resources, DEX and provisioning, and kiosk on and off in one output folder", evidence


def part_test_scene(c):
    """the test game with the project's own census run of the renderer's test scene, within the Vulkan core limits, and its APK by every rule"""
    project, out = c.work / "project-test-scene", c.work / "out-test-scene"
    fresh(project, out)
    copy_project(c.root / "tests/testgame/project", project)
    for_check(project, c.args.plugin, c.args.plugin_arm32, test_scene=True)
    seed_shaders(c.work, project)
    apk, log = build(c.args, "the C++ test game with its census of the renderer's test scene", project, out, [], c.env)
    if apk is None:
        return [f"the build with the test scene's census: {log}"], "", {}
    found, _, _, _, so_count, asset_count = check(c.args, c.tools, c.java, c.sdks, apk, False)
    return [f"test scene: {f}" for f in found], f"the APK with the test scene's census, {apk.stat().st_size} bytes, {so_count} libraries, {asset_count} assets", {"jage-build-test-scene.txt": log}


def part_keystore(c):
    """a product keystore refused on development-keyed content and accepted on a release-keyed copy of the runtime, the profile's three tiers shipped"""
    findings, summary, log = keystore_builds(c.args, c.root, c.work, c.env, c.signing, c.sdks, c.tools, c.java)
    return findings, summary, {"jage-build-keystore.txt": log}


def part_ar_kiosk(c):
    """the C++ test game as an AR kiosk: the common rules, the kiosk checks and the AR checks on one APK"""
    findings, log, evidence, summary = ar_kiosk_build(c.args, c.tools, c.java, c.sdks, c.root, c.work, c.env)
    evidence["jage-build-ar-kiosk.txt"] = log
    return findings, summary, evidence


def part_csharp(c):
    """the C# test game alone, built twice, each with NativeAOT into an empty cache of its own"""
    if not c.args.assembly:
        return ["the part csharp needs --assembly, the host build's TestGame.dll"], "", {}
    findings, summary, log = csharp_game(c.args, c.root, c.work, c.env, c.sdks, c.tools, c.java)
    return findings, summary, {"jage-build-csharp.txt": log}


# the variables that would let an installed jage find a part of its engine anywhere but in its own folder
ENGINE_VARIABLES = ("JAGE_DOTNET_ROOT", "DOTNET_ROOT", "JAGE_SHADER_LIBRARY", "JAGE_SHADER_DEPENDENCIES", "JAGE_FONT_LIBRARY", "JAGE_RUNTIME_ASSEMBLY", "JAGE_TESTING_ASSEMBLY",
                    "JAGE_WATER_DATA", "JAGE_ROOT")


def installed_pack_findings(engine):
    """each installed Android runtime brings the NativeAOT pack its aot entry names; the install's own feed is its only other package source"""
    findings = []
    for folder, want_rid in (("android-arm64-v8a", "android-arm64"), ("android-armeabi-v7a", "android-arm")):
        runtime = json.loads((engine / "player/runtimes" / folder / "runtime.json").read_text(encoding="utf-8"))
        rid, version = runtime.get("aot", {}).get("rid", ""), runtime.get("aot", {}).get("runtime_version", "")
        if rid != want_rid or not version:
            findings.append(f"the {folder} runtime's aot entry names rid '{rid}' and runtime version '{version}', not {want_rid} and a version")
            continue
        feed = engine / "player/runtimes" / folder / "nuget"
        pack = feed / f"microsoft.netcore.app.runtime.nativeaot.{rid}.{version}.nupkg"
        if not pack.is_file() or pack.stat().st_size == 0:
            findings.append(f"the installed {folder} runtime holds no nuget/{pack.name}: {sorted(p.name for p in feed.glob('*.nupkg'))}")
    sources = re.findall(r'<add key="[^"]*" value="([^"]*)"', (engine / "csharp/NuGet.config").read_text(encoding="utf-8"))
    if sources != ["../share/jage/nuget"]:
        findings.append(f"the installed engine's csharp/NuGet.config names the package sources {sources}, not ../share/jage/nuget alone")
    return findings


def installed_engine(c, scratch):
    """the host build tree installed into scratch/engine with both Android runtimes placed beside the host's: the arguments of its jage, an
    environment without the session's engine variables and with a NativeAOT cache of its own, and the findings on its feed; None and the
    reason when the install fails"""
    a = c.args
    if not (a.host_build and a.cmake):
        return None, "needs --host-build and --cmake", None, []
    host = pathlib.Path(a.host_build)
    missing = [f"{want}: build the target {target} of the host preset" for want, target in ((host / "player/runtime/runtime.json", "jage_player_runtime"),
                                                                                       (host / "csharp/bin/Jage.Runtime.dll", "jage_csharp"),
                                                                                       (host / "share/jage/docs/manual/html/index.html", "jage_manual_html")) if not want.is_file()]
    if missing:
        return None, "; ".join(f"missing {m}" for m in missing), None, []
    exe = ".exe" if os.name == "nt" else ""
    engine = scratch / "engine"
    start = begin("cmake --install of the host build tree")
    r = run([a.cmake, "--install", str(host), "--prefix", str(engine)])
    end("cmake --install of the host build tree", start)
    if r.returncode != 0:
        return None, f"cmake --install of {host} failed ({r.returncode}): {(r.stdout + r.stderr).strip()[-1500:]}", None, []
    placed64 = engine / "player/runtimes/android-arm64-v8a"
    placed32 = engine / "player/runtimes/android-armeabi-v7a"
    for src, dst in ((a.runtime, placed64), (a.runtime_arm32, placed32)):
        shutil.rmtree(dst, ignore_errors=True)
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copytree(src, dst, symlinks=True)
    installed = argparse.Namespace(**{**vars(a), "jage": str(engine / "bin" / f"jage{exe}"), "runtime": str(placed64), "runtime_arm32": str(placed32)})
    env = {k: v for k, v in c.env.items() if k not in ENGINE_VARIABLES}
    env["JAGE_NATIVE_CACHE"] = str(scratch / "native-cache")
    return installed, "", env, installed_pack_findings(engine)


def part_installed(c):
    """the C# test game's two-ABI APK built by an installed engine alone: the host build tree installed, both Android runtimes placed beside the host's,
    both packs in the install's feed, no --runtime and none of the session's engine variables"""
    a = c.args
    if not a.assembly:
        return ["the part installed needs --assembly, --host-build and --cmake"], "", {}
    with temp_dir("installed-engine") as scratch:
        scratch = pathlib.Path(scratch)
        installed, failed, env, findings = installed_engine(c, scratch)
        if installed is None:
            return [f"the part installed {failed}"], "", {}
        project = scratch / "project"
        copy_project(c.root / "tests/testgame/project", project)
        for_check(project, a.plugin, a.plugin_arm32)
        seed_shaders(c.work, project)
        apk, log = build(installed, "the C# test game, built by the installed engine alone", project, scratch / "out", [], env, ["--assembly", a.assembly], runtimes=False)
        if apk is None:
            return findings + [f"the installed engine's build: {log}"], "", {"jage-build-installed.txt": log}
        found, _, _, verified, so_count, asset_count = check(installed, c.tools, c.java, c.sdks, apk, True)
        findings += [f"installed engine: {f}" for f in found]
        log += verified.stdout + verified.stderr
        summary = f"{apk.name} of the installed engine, {apk.stat().st_size} bytes, {so_count} libraries, {asset_count} assets, both packs (android-arm64 and android-arm) in its feed"
    return findings, summary, {"jage-build-installed.txt": log}


def part_java(c):
    """the test game with its own Java, jars, manifest parts and resources (player.android_java): twins, the parts in the APK, {} and a refusal"""
    findings, log, evidence, summary = project_java_builds(c.args, c.tools, c.java, c.sdks, c.root, c.work, c.env, built_apk(c))
    evidence["jage-build-project-java.txt"] = log
    return findings, summary, evidence


BUNDLETOOL_VERSION = "1.18.3"  # android::kBundletool
BUNDLETOOL_SHA256 = "a099cfa1543f55593bc2ed16a70a7c67fe54b1747bb7301f37fdfd6d91028e29"  # android::kBundletoolSha256
# android::stored_entry's rule: the entries an APK stores and the bundle's uncompressedGlob keeps stored
STORED_SUFFIXES = (".jpg", ".jpeg", ".png", ".gif", ".webp", ".wav", ".mp2", ".mp3", ".ogg", ".aac", ".mid", ".midi", ".smf", ".jet", ".rtttl", ".imy",
                   ".xmf", ".amr", ".awb", ".mpg", ".mpeg", ".mp4", ".m4a", ".m4v", ".3gp", ".3gpp", ".3g2", ".3gpp2", ".wma", ".wmv", ".webm", ".mkv", ".jagepack")
SKIPPED = 77  # SKIP_RETURN_CODE of android.aab


def jdk_tool(c, name):
    """a tool of the JDK whose java the check runs"""
    return str(pathlib.Path(c.java).with_name(name + (".exe" if os.name == "nt" else "")))


def proto_fields(data):
    """one protobuf message's fields as (number, value): varints as int, length-delimited fields as bytes"""
    out, i = [], 0

    def varint():
        nonlocal i
        shift = value = 0
        while True:
            byte = data[i]
            i += 1
            value |= (byte & 0x7F) << shift
            if byte < 0x80:
                return value
            shift += 7
    while i < len(data):
        key = varint()
        number, wire = key >> 3, key & 7
        if wire == 0:
            out.append((number, varint()))
        elif wire == 2:
            size = varint()
            out.append((number, data[i:i + size]))
            i += size
        elif wire in (1, 5):
            i += 8 if wire == 1 else 4
        else:
            raise ValueError(f"wire type {wire} at byte {i}")
    return out


def field(fields, number, default=None):
    found = [v for n, v in fields if n == number]
    return found[0] if found else default


def bundle_config_findings(config, stored, has_tcf=False):
    """BundleConfig.pb by bundletool's config.proto: bundletool 1, optimizations 2 (splits_config 1, uncompress_native_libraries 2), compression 3"""
    findings = []
    top = proto_fields(config)
    version = field(proto_fields(field(top, 1, b"")), 2, b"").decode()
    if version != BUNDLETOOL_VERSION:
        findings.append(f"BundleConfig.pb names bundletool {version!r}, not {BUNDLETOOL_VERSION}")
    optimizations = proto_fields(field(top, 2, b""))
    dimensions = [proto_fields(v) for n, v in proto_fields(field(optimizations, 1, b"")) if n == 1]
    want_dims = [(1, 1), (4, 0)] if has_tcf else [(1, 1)]
    if [(field(d, 1, 0), field(d, 2, 0)) for d in dimensions] != want_dims:
        findings.append(f"BundleConfig.pb split dimensions {[(field(d, 1, 0), field(d, 2, 0)) for d in dimensions]} != expected {want_dims}")
    if has_tcf and len(dimensions) == 2:
        strip = proto_fields(field(dimensions[1], 3, b""))
        if field(strip, 1, 0) != 1 or field(strip, 2, b"") != b"":
            findings.append(f"BundleConfig.pb TCF suffixStripping is not enabled with empty defaultSuffix: {strip}")
    native = proto_fields(field(optimizations, 2, b""))
    if field(native, 1, 0) != 1 or field(native, 2, 0) != 2:
        findings.append(f"BundleConfig.pb does not keep libraries uncompressed with PAGE_ALIGNMENT_16K: {native}")
    globs = [v.decode() for n, v in proto_fields(field(top, 3, b"")) if n == 1]
    ruled = [n for n in stored if n.lower().endswith(STORED_SUFFIXES)]
    if globs != sorted(globs) or not set(globs) <= set(stored) or not set(ruled) <= set(globs):
        findings.append(f"BundleConfig.pb's uncompressedGlob is not a sorted set of the APK's stored entries holding every entry of the stored rule: {sorted((set(globs) - set(stored)) | (set(ruled) - set(globs)))[:5]}")
    return findings


def jar_manifest_findings(z):
    """every entry outside META-INF in META-INF/MANIFEST.MF with its SHA-256, and one signature file pair"""
    findings = []
    text = z.read("META-INF/MANIFEST.MF").decode("utf-8").replace("\r\n", "\n").replace("\n ", "")
    digests = {name: (bits, digest) for name, bits, digest in re.findall(r"^Name: (.+)\nSHA-(256|384|512)-Digest: (\S+)$", text, re.M)}
    for info in z.infolist():
        if info.filename.startswith("META-INF/") or info.is_dir():
            continue
        bits, digest = digests.get(info.filename, ("256", ""))
        want = base64.b64encode(hashlib.new(f"sha{bits}", z.read(info)).digest()).decode()
        if digest != want:
            findings.append(f"META-INF/MANIFEST.MF lacks the SHA-{bits} of {info.filename}")
            break
    signatures = sorted(n for n in z.namelist() if re.fullmatch(r"META-INF/[^/]+\.(SF|RSA|EC)", n))
    if len(signatures) != 2:
        findings.append(f"the bundle carries {signatures} as its JAR signature, one .SF and one .RSA or .EC expected")
    return findings


def bundle_findings(c, aab, apk, asset_packs):
    """bundletool-free: the bundle's layout read as a zip against the APK beside it; returns findings and the entries the APK stores"""
    findings = []
    with zipfile.ZipFile(aab) as z, zipfile.ZipFile(apk) as a:
        names = z.namelist()
        signature = [n for n in names if n.startswith("META-INF/")]
        if names[:len(signature)] != ["META-INF/MANIFEST.MF"] + sorted(n for n in signature if n != "META-INF/MANIFEST.MF") or names[len(signature):] != sorted(names[len(signature):]):
            findings.append(f"the bundle's entries are not META-INF/MANIFEST.MF, the signature files and then the rest by name: {names[:4]}")
        for want in ("BundleConfig.pb", "base/manifest/AndroidManifest.xml", "base/resources.pb", "base/native.pb", "base/assets.pb", "META-INF/MANIFEST.MF"):
            if want not in names:
                findings.append(f"the bundle has no {want}")
        if findings:
            return findings, []
        apk_names = a.namelist()
        stored = sorted(n for n in apk_names if a.getinfo(n).compress_type == zipfile.ZIP_STORED and not n.startswith(("lib/", "META-INF/")) and n not in ("AndroidManifest.xml", "resources.arsc"))
        packs = [n for n in apk_names if re.fullmatch(r"assets/packs/[^/]+\.jagepack", n)]
        tcf_map = {}
        for n in packs:
            m_tcf = re.search(r"\.textures-(astc|etc2)(?:-\d+)?\.jagepack$", n)
            if m_tcf:
                tcf_map[n] = m_tcf.group(1)
        has_tcf = "astc" in tcf_map.values() and "etc2" in tcf_map.values()
        findings += bundle_config_findings(z.read("BundleConfig.pb"), stored, has_tcf=has_tcf)
        moved = {}
        for name in apk_names:
            if name.startswith("lib/") or name.startswith("assets/") or re.fullmatch(r"classes\d*\.dex", name):
                inside = "base/" + ("dex/" + name if name.endswith(".dex") and "/" not in name else name)
                if has_tcf and name in tcf_map:
                    fmt = tcf_map[name]
                    leaf = name[len("assets/packs/"):]
                    targeted = f"jage_textures/assets/packs#tcf_{fmt}/{leaf}"
                    fallback = f"jage_textures/{name}"
                    moved.setdefault("jage_textures", []).append(name)
                    for target in (targeted, fallback):
                        if target not in names:
                            findings.append(f"the bundle has no {target} for the APK's {name}")
                        elif z.read(target) != a.read(name):
                            findings.append(f"the bundle's {target} is not the APK's {name}")
                    continue
                if asset_packs and name in packs:
                    module = next((n.split("/")[0] for n in names if n.endswith("/" + name) and not n.startswith("base/")), None)
                    if module is None or not re.fullmatch(r"jage_packs(_\d+)?", module):
                        findings.append(f"{name} is in no asset pack jage_packs, jage_packs_2, ...")
                        continue
                    inside = f"{module}/{name}"
                    moved.setdefault(module, []).append(name)
                if inside not in names:
                    findings.append(f"the bundle has no {inside} for the APK's {name}")
                elif z.read(inside) != a.read(name):
                    findings.append(f"the bundle's {inside} is not the APK's {name}")
        if asset_packs and not any(m.startswith("jage_packs") for m in moved):
            findings.append("player.android_asset_packs moved no pack into an asset pack")
        allowed_extra = {"jage_textures"} if has_tcf else set()
        if not asset_packs and any(not n.startswith(("base/", "META-INF/")) and n != "BundleConfig.pb" and n.split("/")[0] not in allowed_extra for n in names):
            findings.append(f"a bundle without player.android_asset_packs and under Google Play's limit has unexpected modules: {sorted({n.split('/')[0] for n in names})}")
        for module in moved:
            for want in (f"{module}/manifest/AndroidManifest.xml", f"{module}/assets.pb"):
                if want not in names:
                    findings.append(f"the asset pack has no {want}")
        if "base/assets/jage-assets.idx" in names and sorted(z.read("base/assets/jage-assets.idx").decode().splitlines()) != sorted(n[len("assets/"):] for n in apk_names if n.startswith("assets/")):
            findings.append("the base module's asset index does not list every asset of the app, the packs in asset packs among them")
        findings += jar_manifest_findings(z)
    return findings, stored


def universal_from_base(c, aab, folder):
    """bundletool-free: the bundle's modules as one APK, the proto manifest and resources made binary by aapt2 convert, zipalign -P 16, apksigner"""
    exe = ".exe" if os.name == "nt" else ""
    folder.mkdir(parents=True, exist_ok=True)
    proto, binary, aligned, signed = folder / "proto.apk", folder / "binary.apk", folder / "aligned.apk", folder / "universal-convert.apk"
    with zipfile.ZipFile(aab) as z, zipfile.ZipFile(proto, "w") as out:
        for info in z.infolist():
            module, _, rest = info.filename.partition("/")
            if module in ("META-INF", "BundleConfig.pb") or rest in ("native.pb", "assets.pb") or (module != "base" and not rest.startswith("assets/")) or "#tcf_" in rest:
                continue
            name = "AndroidManifest.xml" if rest == "manifest/AndroidManifest.xml" else rest[len("dex/"):] if rest.startswith("dex/") else rest
            out.writestr(zipfile.ZipInfo(name, (1981, 1, 1, 0, 0, 0)), z.read(info), zipfile.ZIP_DEFLATED)
    r = run([str(c.tools / f"aapt2{exe}"), "convert", "--output-format", "binary", "-o", str(binary), str(proto)])
    if r.returncode != 0:
        return None, f"aapt2 convert: {(r.stdout + r.stderr).strip()[-600:]}"
    restored = folder / "stored.apk"
    with zipfile.ZipFile(binary) as z, zipfile.ZipFile(restored, "w") as out:
        for info in z.infolist():
            keep = info.filename.startswith("lib/") or info.filename == "resources.arsc" or info.filename.endswith(".jagepack") or z.getinfo(info.filename).compress_type == zipfile.ZIP_STORED
            out.writestr(zipfile.ZipInfo(info.filename, (1981, 1, 1, 0, 0, 0)), z.read(info), zipfile.ZIP_STORED if keep else zipfile.ZIP_DEFLATED)
    r = run([str(c.tools / f"zipalign{exe}"), "-P", "16", "-f", "4", str(restored), str(aligned)])
    if r.returncode != 0:
        return None, f"zipalign: {(r.stdout + r.stderr).strip()[-600:]}"
    r = run([c.java, "-jar", str(c.tools / "lib/apksigner.jar"), "sign", "--ks", str(c.keystore), "--ks-key-alias", "androiddebugkey", "--ks-pass", "env:JAGE_APK_TEST_PASSWORD",
             "--min-sdk-version", c.sdks[0], "--out", str(signed), str(aligned)], c.env)
    if r.returncode != 0:
        return None, f"apksigner sign: {(r.stdout + r.stderr).strip()[-600:]}"
    return signed, ""


def universal_from_bundletool(c, bundletool, aab, folder):
    """bundletool build-apks --mode=universal with the pinned aapt2 and the test's debug key: its universal.apk"""
    exe = ".exe" if os.name == "nt" else ""
    folder.mkdir(parents=True, exist_ok=True)
    password = folder / "password.txt"
    password.write_text(c.env["JAGE_APK_TEST_PASSWORD"], encoding="utf-8")
    password.chmod(0o600)
    apks = folder / "universal.apks"
    try:
        r = run([c.java, "-jar", bundletool, "build-apks", f"--bundle={aab}", f"--output={apks}", "--overwrite", "--mode=universal", f"--aapt2={c.tools / f'aapt2{exe}'}",
                 f"--ks={c.keystore}", "--ks-key-alias=androiddebugkey", f"--ks-pass=file:{password}"])
    finally:
        password.unlink(missing_ok=True)
    if r.returncode != 0:
        return None, f"bundletool build-apks: {(r.stdout + r.stderr).strip()[-600:]}"
    with zipfile.ZipFile(apks) as z:
        (folder / "universal.apk").write_bytes(z.read("universal.apk"))
    return folder / "universal.apk", ""


def device_spec_tcf_findings(c, bundletool, aab, folder):
    """bundletool build-apks --device-spec for ASTC and ETC2-only devices: each gets only its matching texture pack, stored uncompressed"""
    exe = ".exe" if os.name == "nt" else ""
    folder.mkdir(parents=True, exist_ok=True)
    password = folder / "password.txt"
    password.write_text(c.env["JAGE_APK_TEST_PASSWORD"], encoding="utf-8")
    password.chmod(0o600)
    findings = []
    sizes = {}
    specs = {
        "astc": {"supportedAbis": ["arm64-v8a"], "supportedLocales": ["en"], "screenDensity": 420, "sdkVersion": 34,
                 "deviceFeatures": ["reqGlEsVersion=0x30002"], "glExtensions": ["GL_KHR_texture_compression_astc_ldr"]},
        "etc2": {"supportedAbis": ["arm64-v8a"], "supportedLocales": ["en"], "screenDensity": 420, "sdkVersion": 29,
                 "deviceFeatures": ["reqGlEsVersion=0x30000"], "glExtensions": []},
    }
    try:
        for want, spec in specs.items():
            other = "etc2" if want == "astc" else "astc"
            spec_file = folder / f"spec-{want}.json"
            spec_file.write_text(json.dumps(spec), encoding="utf-8")
            apks = folder / f"{want}.apks"
            r = run([c.java, "-jar", bundletool, "build-apks", f"--bundle={aab}", f"--output={apks}", "--overwrite",
                     f"--device-spec={spec_file}", f"--aapt2={c.tools / f'aapt2{exe}'}",
                     f"--ks={c.keystore}", "--ks-key-alias=androiddebugkey", f"--ks-pass=file:{password}"])
            if r.returncode != 0:
                findings.append(f"bundletool build-apks --device-spec {want}: {(r.stdout + r.stderr).strip()[-600:]}")
                continue
            found_want, found_other, total = [], [], 0
            with zipfile.ZipFile(apks) as z:
                for member in z.namelist():
                    if not member.endswith(".apk"):
                        continue
                    raw = z.read(member)
                    total += len(raw)
                    with zipfile.ZipFile(io.BytesIO(raw)) as az:
                        for info in az.infolist():
                            if f".textures-{want}" in info.filename and info.filename.endswith(".jagepack"):
                                found_want.append((info.filename, info.compress_type))
                            if f".textures-{other}" in info.filename and info.filename.endswith(".jagepack"):
                                found_other.append(info.filename)
            sizes[want] = total
            if not found_want or any(ct != zipfile.ZIP_STORED for _, ct in found_want):
                findings.append(f"device-spec {want} missing stored {want} texture pack: {found_want}")
            if found_other:
                findings.append(f"device-spec {want} unexpectedly carries {other} texture pack: {found_other}")
    finally:
        password.unlink(missing_ok=True)
    return findings, sizes


def bundletool_validate(c, bundletool, aab, label):
    """bundletool validate: the acceptance of the ticket, exit 0 on the bundle"""
    r = run([c.java, "-jar", bundletool, "validate", f"--bundle={aab}"])
    return [] if r.returncode == 0 else [f"bundletool validate of the {label}: {(r.stdout + r.stderr).strip()[-600:]}"]


def jar_verified(c, aab, label):
    """jarsigner -verify: verified, and the signature files before the entries a JarInputStream reads"""
    r = run([jdk_tool(c, "jarsigner"), "-J-Duser.language=en", "-J-Duser.region=US", "-verify", str(aab)])
    if r.returncode != 0 or "jar verified." not in r.stdout or "JarInputStream" in r.stdout:
        return [f"jarsigner -verify of the {label}: {(r.stdout + r.stderr).strip()[-600:]}"]
    return []


def bundletool_jar():
    """JAGE_BUNDLETOOL: unset skips the part; set, it names the pinned jar or the part fails"""
    if "JAGE_BUNDLETOOL" not in os.environ:
        return None, ""
    jar = pathlib.Path(os.environ["JAGE_BUNDLETOOL"])
    if not jar.is_file():
        return None, f"JAGE_BUNDLETOOL is set and names no file: {jar}"
    sha = hashlib.sha256(jar.read_bytes()).hexdigest()
    if sha != BUNDLETOOL_SHA256:
        return None, f"JAGE_BUNDLETOOL names {jar}, SHA-256 {sha}, not bundletool {BUNDLETOOL_VERSION}'s {BUNDLETOOL_SHA256}"
    return str(jar.resolve()), ""


def part_bundle(c):
    """the store bundle beside the APK: a debug bundle with a relative --bundletool, the upload bundle twice and once by jarsigner, each validated"""
    bundletool, wrong = bundletool_jar()
    if wrong:
        return [wrong], "", {}
    if bundletool is None:
        print(f"check_apk: skipped: JAGE_BUNDLETOOL is not set (bundletool-all-{BUNDLETOOL_VERSION}.jar, tools/ci/android_bundletool.sh or jage engine module install android --part bundletool)")
        return None, "", {}
    apk_a = built_apk(c)
    project = c.work / "project-bundle"
    upload_outs = [c.work / "out-bundle-upload", c.work / "out-bundle-upload-second"]
    fresh(project, c.work / "out-bundle-1", *upload_outs, c.work / "out-bundle-jarsigner", c.work / "out-bundle-refused", c.work / "universal")
    copy_project(c.root / "tests/testgame/project", project)
    for_check(project, c.args.plugin, c.args.plugin_arm32)
    seed_shaders(c.work, project)
    findings, evidence = [], {}
    # the debug bundle, its bundletool named relative to the working directory: the build hashes and runs that one file
    out = c.work / "out-bundle-1"
    relative = os.path.relpath(bundletool)
    apk, log = build(c.args, "the C++ test game with --bundle and a relative --bundletool", project, out, ["--bundle", "--bundletool", relative, "--json"], c.env)
    evidence["jage-build-bundle-debug.txt"] = log
    if apk is None:
        return [f"the debug bundle build: {log}"], "", evidence
    report = json.loads(log[log.index("{"):log.rindex("}") + 1])
    aab = pathlib.Path(report.get("aab", ""))
    debug_packs = [p.get("name") for p in (report.get("aab_asset_packs") or [])]
    if aab.parent != out or not aab.is_file() or report.get("aab_signing") != "debug" or report.get("aab_signer") != "apksigner" or debug_packs not in ([], ["jage_textures"]) \
            or not pathlib.Path(report.get("aab_bundletool", "")).is_absolute() or pathlib.Path(report.get("aab_bundletool", "")).resolve() != pathlib.Path(bundletool):
        return findings + [f"the debug bundle reports aab {report.get('aab')}, signing {report.get('aab_signing')} by {report.get('aab_signer')}, asset packs {report.get('aab_asset_packs')}, "
                           f"bundletool {report.get('aab_bundletool')} for {relative}"], "", evidence
    if apk.read_bytes() != apk_a.read_bytes():
        findings.append(f"the APK beside the bundle ({apk}) is not (a)'s APK bytes")
    if not (out / "apk-work" / "bundle" / "BundleConfig.json").is_file():
        findings.append("apk-work/bundle/BundleConfig.json is not left for inspection")
    if any(p.suffix == ".aab" for p in (c.work / "out-a").iterdir()) or (c.work / "out-a" / "apk-work" / "bundle").exists():
        findings.append("a build without --bundle wrote a bundle or apk-work/bundle")
    found, stored = bundle_findings(c, aab, out / apk_a.name, False)
    findings += found + jar_verified(c, aab, "debug bundle") + bundletool_validate(c, bundletool, aab, "debug bundle")
    if "jage_textures" in debug_packs:
        tcf_found, tcf_sizes = device_spec_tcf_findings(c, bundletool, aab, c.work / "tcf-debug")
        findings += tcf_found
        evidence["tcf-device-spec-sizes.json"] = json.dumps(tcf_sizes, indent=2) + "\n"
    # a universal APK from the bundle without bundletool, and bundletool's own: both pass the APK rules
    for label, (universal, error) in (("aapt2 convert", universal_from_base(c, aab, c.work / "universal" / "convert")),
                                      ("bundletool build-apks", universal_from_bundletool(c, bundletool, aab, c.work / "universal" / "bundletool"))):
        if universal is None:
            findings.append(f"the universal APK by {label}: {error}")
            continue
        found, *_ = check(c.args, c.tools, c.java, c.sdks, universal, False)
        findings += [f"the universal APK by {label}: {f}" for f in found]
    # --release with --bundle and no keystore: refused before the build, exit 2, naming --keystore
    refused = run([c.args.jage, "build", str(project), "--platform", "android", "--out", str(c.work / "out-bundle-refused"), "--release", "--bundle", "--bundletool", bundletool], c.env)
    evidence["jage-build-bundle-refused.txt"] = refused.stdout + refused.stderr
    if refused.returncode != 2 or "--keystore" not in refused.stdout or (c.work / "out-bundle-refused").exists():
        findings.append(f"--release --bundle without --keystore exits {refused.returncode}: {(refused.stdout + refused.stderr).strip()[-300:]}")
    # the upload key: a keystore made for this run, its password only in the environment, the content signed with a release key, the packs in asset packs
    upload, password_env = c.work / "keys/upload.p12", "JAGE_AAB_UPLOAD_PASSWORD"
    upload.unlink(missing_ok=True)
    env = dict(c.env, JAGE_AAB_UPLOAD_PASSWORD=secrets.token_urlsafe(24), JAGE_BUILD_SIGNING_KEY=TEST_RELEASE_SEED)
    made = run([jdk_tool(c, "keytool"), "-genkeypair", "-keystore", str(upload), "-storetype", "PKCS12", "-alias", "upload", "-keyalg", "RSA",
                "-keysize", "2048", "-validity", "10000", "-dname", "CN=JAGE test upload key", "-storepass:env", password_env, "-keypass:env", password_env], env)
    if made.returncode != 0:
        return findings + [f"keytool -genkeypair: {(made.stdout + made.stderr).strip()[-600:]}"], "", evidence
    settings = project / "project.json"
    data = json.loads(settings.read_text(encoding="utf-8"))
    data["settings"]["player"]["android_bundle"] = True
    data["settings"]["player"]["android_asset_packs"] = True
    settings.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    signing = ["--keystore", str(upload), "--key-alias", "upload", "--keystore-pass-env", password_env, "--release", "--sequence", "7", "--bundletool", bundletool, "--json"]
    uploads = []
    for i, (out, extra) in enumerate(((upload_outs[0], []), (upload_outs[1], []), (c.work / "out-bundle-jarsigner", ["--bundle-signer", "jarsigner"]))):
        signer = "jarsigner" if extra else "apksigner"
        label = f"the upload-key bundle with asset packs by {signer}" + (f" ({i + 1})" if not extra else "")
        apk, log = build(c.args, label, project, out, signing + extra, env)
        evidence[f"jage-build-bundle-upload-{i + 1}.txt"] = log
        if env[password_env] in log:
            findings.append(f"{label}: the upload key's password is in the build's output")
        if apk is None:
            return findings + [f"{label}: {log}"], "", evidence
        leaked = [str(f) for f in out.rglob("*") if f.is_file() and env[password_env].encode() in f.read_bytes()]
        if leaked:
            findings.append(f"{label}: the upload key's password is in {leaked[:3]}")
        report = json.loads(log[log.index("{"):log.rindex("}") + 1])
        packs = report.get("aab_asset_packs") or []
        aab = pathlib.Path(report["aab"])
        pack_names = [p.get("name") for p in packs]
        if report.get("aab_signing") != "release" or report.get("aab_signer") != signer or "jage_packs" not in pack_names:
            findings.append(f"{label} reports signing {report.get('aab_signing')} by {report.get('aab_signer')} and asset packs {packs}")
        found, _ = bundle_findings(c, aab, apk, True)
        findings += [f"{label}: {f}" for f in found] + jar_verified(c, aab, label) + bundletool_validate(c, bundletool, aab, label)
        certificate = run([jdk_tool(c, "keytool"), "-printcert", "-jarfile", str(aab)])
        if "CN=JAGE test upload key" not in certificate.stdout:
            findings.append(f"{label} is not signed by the run's upload key: {(certificate.stdout + certificate.stderr).strip()[-400:]}")
        with zipfile.ZipFile(aab) as z:
            manifest = z.read("base/manifest/AndroidManifest.xml")
        if b"debuggable" in manifest or b"testOnly" in manifest:
            findings.append(f"{label}: the base module's manifest names debuggable or testOnly")
        uploads.append(aab)
    if uploads[0].read_bytes() != uploads[1].read_bytes():
        findings.append(f"two upload-key bundles of the same input by apksigner differ: {uploads[0]} and {uploads[1]}")
    # bundletool fuses the asset pack into the universal APK of the upload bundle: the APK rules, versionCode 7 of --sequence
    universal, error = universal_from_bundletool(c, bundletool, uploads[0], c.work / "universal" / "upload")
    if universal is None:
        findings.append(f"the universal APK of the upload bundle: {error}")
    else:
        found, *_ = check(c.args, c.tools, c.java, c.sdks, universal, False, TEST_RELEASE_PUBLIC_KEY)
        findings += [f"the universal APK of the upload bundle: {f}" for f in found]
        exe = ".exe" if os.name == "nt" else ""
        badging = run([str(c.tools / f"aapt2{exe}"), "dump", "badging", str(universal)])
        if "versionCode='7'" not in badging.stdout:
            findings.append(f"the universal APK of the upload bundle is not versionCode 7: {badging.stdout[:200]}")
        with zipfile.ZipFile(universal) as z:
            if not any(n.startswith("assets/packs/") and n.endswith(".jagepack") for n in z.namelist()):
                findings.append("the universal APK of the upload bundle holds no pack of the asset pack")
    sha = hashlib.sha256(uploads[0].read_bytes()).hexdigest()
    evidence["aab-sha256.txt"] = "".join(f"{hashlib.sha256(b.read_bytes()).hexdigest()}  {b.parent.name}/{b.name}\n" for b in uploads)
    return findings, (f"debug bundle by a relative --bundletool, validated, jarsigner-verified, its universal APKs by aapt2 convert and bundletool pass the APK rules; "
                      f"upload-key bundles with asset packs twice the same bytes (SHA-256 {sha}) and once by jarsigner, each validated and verified; "
                      f"--release without --keystore exits 2"), evidence


PART_STEPS = {"cpp": part_cpp, "twin-even": part_twin_even, "twin-odd": part_twin_odd, "kiosk": part_kiosk, "test-scene": part_test_scene, "keystore": part_keystore, "ar-kiosk": part_ar_kiosk, "csharp": part_csharp, "java": part_java, "installed": part_installed, "bundle": part_bundle}


def main():
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    parser = argparse.ArgumentParser()
    for name in ("--jage", "--root", "--runtime", "--runtime-arm32", "--module", "--module-arm32", "--census-module", "--plugin", "--plugin-arm32", "--readelf", "--work"):
        parser.add_argument(name, required=True)
    parser.add_argument("--assembly")
    parser.add_argument("--host-build")
    parser.add_argument("--cmake")
    parser.add_argument("--evidence")
    parser.add_argument("--part", choices=PARTS + ("all",), default="all")
    args = parser.parse_args()
    root = pathlib.Path(args.root)
    build_tools, platform, target_sdk, min_sdk = pins(root)
    missing = missing_tools(args, build_tools, platform)
    if not pathlib.Path(args.plugin).is_file():
        missing.append(f"the arm64 test plugin at {args.plugin}: build the preset android-arm64")
    if not pathlib.Path(args.plugin_arm32).is_file():
        missing.append(f"the arm32 test plugin at {args.plugin_arm32}: build the preset android-arm32")
    if missing:
        for m in missing:
            print(f"check_apk: missing {m}")
        return 1
    tools = pathlib.Path(os.environ["ANDROID_HOME"]) / "build-tools" / build_tools
    exe = ".exe" if os.name == "nt" else ""
    java = str(pathlib.Path(os.environ["JAVA_HOME"]) / "bin" / f"java{exe}")
    work = work_folder(args.work, os.environ)
    global PACKAGE
    PACKAGE = test_game_package(root)
    # an export home of its own, so a platform module the user installed never stands in for ANDROID_HOME and JAVA_HOME (manual 28, "Platform modules")
    env = dict(os.environ, JAGE_BATCH="1", JAGE_APK_TEST_PASSWORD="android", JAGE_ANDROID_DEBUG_KEYSTORE=str(work / "keys/debug.keystore"), JAGE_EXPORT_HOME=str(work / "export-home"))
    c = Context(args, tools, java, work, env, (min_sdk, target_sdk))
    failed = False
    for part in PARTS if args.part == "all" else (args.part,):
        if part == "cpp":
            shutil.rmtree(work, ignore_errors=True)
        elif built_apk(c) is None:
            print(f"check_apk: the part {part} needs the C++ APK, its shader cache and its debug key of the part cpp in {work} (ctest android.apk)")
            return 1
        findings, summary, evidence = PART_STEPS[part](c)
        if findings is None:
            return SKIPPED
        if args.evidence:
            folder = pathlib.Path(args.evidence)
            folder.mkdir(parents=True, exist_ok=True)
            for name, content in evidence.items():
                (folder / name).write_text(content, encoding="utf-8")
        for line in findings:
            print(f"check_apk: {line}")
        if findings:
            failed = True
            if part == "cpp":
                break
        else:
            print(f"check_apk: [{time.monotonic() - STARTED:6.1f} s] part {part} passes: {summary}, and its APKs' target licence texts", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
