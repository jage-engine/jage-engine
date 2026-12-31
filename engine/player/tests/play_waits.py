"""The frames of play wait for no GPU on every platform: the test game's hook upload-in-play under the splash, offscreen on a fixed clock,
its report's play.gpu_waits 0 on both threads that work on a frame; a wait injected on the render thread is counted and names its frame;
on the wall clock the hook's text in play has glyphs no page set holds, rasterised on jobs with no frame rasterising a glyph, reading a
font file or waiting (manual 13, "Glyph pages"); 500 small textures bound in one frame of play pack into shared staging buffers with
zero waits; and periodic Screen.Capture and Capture.TakePhoto read back asynchronously with zero GPU or readback waits (manual 26, "Startup report")."""
import contextlib
import json
import os
import pathlib
import shutil
import struct
import subprocess
import sys
import zlib

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from graphics_device import device_declared  # noqa: E402
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

cli, project, assembly = sys.argv[1:]


def png_8x8(r, g, b):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    ihdr = struct.pack(">IIBBBBB", 8, 8, 8, 6, 0, 0, 0)
    row = bytes([0] + [r, g, b, 255] * 8)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(row * 8, 1)) + chunk(b"IEND", b"")


# the runs' own user cache, so no glyph list of an earlier start prefetches the text in play (macOS reads HOME, Linux XDG_CACHE_HOME,
# Windows LOCALAPPDATA)
work_scope = contextlib.ExitStack()
work = work_scope.enter_context(temp_dir("play-waits"))
cache = str(work / "cache")
data_dir = str(work / "data")
os.makedirs(cache)
os.makedirs(data_dir)
private_cache = {"HOME": cache, "XDG_CACHE_HOME": cache, "LOCALAPPDATA": cache, "JAGE_USER_CACHE_DIR": cache, "JAGE_USER_DATA_DIR": data_dir}


def play(tag, extra_env=None, proj=None, hook="upload-in-play", wall=False, frames=None):
    report = str(work / f"{tag}.json")
    env = dict(os.environ, JAGE_TESTGAME_HOOK=hook, **private_cache, **(extra_env or {}))
    count = str(frames) if frames is not None else ("100000" if wall else "600")
    clock = ["--frames", count] if wall else ["--fixed-hz", "60", "--frames", count]
    result = subprocess.run([cli, "play", proj or project, "--assembly", assembly, "--splash", "--offscreen", *clock, "--size", "640x360",
                             "--startup-report", report], env=env, capture_output=True, text=True, timeout=240)
    if result.returncode == 3 and "no native graphics device" in result.stdout + result.stderr:
        if os.path.exists(report):
            os.remove(report)
        assert not device_declared(), f"a graphics device is declared on this machine and none was made: {result.stdout[-1000:]} {result.stderr[-1000:]}"
        print("no graphics device: player.play_waits is not checked")
        sys.exit(77)
    assert result.returncode == 0, (tag, result.returncode, result.stderr[-2000:])
    with open(report, encoding="utf-8") as f:
        data = json.load(f)
    os.remove(report)
    return data, result.stdout


try:
    plain_data, _ = play("plain")
    play_section = plain_data["play"]
    named = [o for o in play_section["built"] if o["kind"] == "create with data"]
    print(f"upload in play: {play_section['frames']} frames of play, {play_section['gpu_waits']} gpu waits, {len(named)} creates with data named, "
          f"{play_section['ui_images_uploaded']} UI images uploaded in play")
    assert play_section["frames"] > 60 and play_section["gpu_waits"] == 0 and play_section["gpu_wait_frames"] == [] and named, play_section
    assert play_section["ui_images_uploaded"] >= 1, play_section

    at = named[0]["frame"] + 10
    waited_data, _ = play("wait", extra_env={"JAGE_PLAYER_WAIT_IN_PLAY": str(at)})
    waited = waited_data["play"]
    print(f"a wait on the render thread at frame {at}: {waited['gpu_waits']} gpu waits, frames {waited['gpu_wait_frames']}")
    assert waited["gpu_waits"] == 1 and waited["gpu_wait_frames"] == [{"frame": at, "waits": 1}], waited

    # three Han glyphs no page set of the test game holds; the private cache holds no list of an earlier start
    text = "\u9F2F\u9F37\u9F39"
    glyph_label = f"the text {text} ({' '.join(f'U+{ord(c):04X}' for c in text)})"
    wall_data, _ = play("wall", extra_env={"JAGE_TESTGAME_PLAY_TEXT": text}, wall=True)
    wall = wall_data["play"]
    print(f"a missed glyph in play on the wall clock, {glyph_label}: {wall['frames']} frames of play, {wall['gpu_waits']} gpu waits, "
          f"{wall['glyphs_rasterised_on_frame']} glyphs rasterised and {wall['font_files_read_on_frame']} font files read on the frame, "
          f"{wall['glyphs_rasterised_on_jobs']} on jobs; texts waited in {wall['text_wait_frames']} frames")
    assert wall["gpu_waits"] == 0 and wall["glyphs_rasterised_on_frame"] == 0 and wall["font_files_read_on_frame"] == 0, (glyph_label, wall)
    assert wall["glyphs_rasterised_on_jobs"] >= 3 and wall["text_wait_frames"] >= 1, (glyph_label, wall)

    with temp_dir("play-small-tex") as tmp:
        burst_proj = os.path.join(tmp, "project")
        copy_project(project, burst_proj)
        tex_dir = os.path.join(burst_proj, "assets", "textures")
        mat_dir = os.path.join(burst_proj, "assets", "materials")
        os.makedirs(tex_dir, exist_ok=True)
        os.makedirs(mat_dir, exist_ok=True)
        for i in range(500):
            with open(os.path.join(tex_dir, f"small-{i:03d}.png"), "wb") as f:
                f.write(png_8x8((i * 53) & 255, (i * 97) & 255, (i * 151) & 255))
            mat = {"format": "jage-material", "version": 1, "shader": "Lit", "textures": {"_BaseMap": f"textures/small-{i:03d}.png"}}
            with open(os.path.join(mat_dir, f"small-{i:03d}.material.json"), "w", encoding="utf-8") as f:
                json.dump(mat, f)
        scan = subprocess.run([cli, "assets", "scan", "--project", burst_proj], capture_output=True, text=True, timeout=120)
        assert scan.returncode == 0, (scan.returncode, scan.stdout[-1000:], scan.stderr[-1000:])
        burst_data, burst_out = play("small-textures", proj=burst_proj, hook="small-textures-in-play")
        bp = burst_data["play"]
        bu = burst_data["uploads"]
        print(f"500 small textures in play: {bp['frames']} frames, {bp['gpu_waits']} gpu waits, "
              f"{bu['store_staging_uploads']} store uploads, staging peak {bu['store_staging_peak_bytes']} B, {bu['store_staging_waits']} store waits")
        assert "500 small textures (500 bound)" in burst_out, burst_out[-1000:]
        assert bp["frames"] > 60 and bp["gpu_waits"] == 0 and bp["gpu_wait_frames"] == [], bp
        assert bu["store_staging_uploads"] >= 500 and bu["store_staging_waits"] == 0 and 0 < bu["store_staging_peak_bytes"] <= 8 * 1024 * 1024, bu

    # Periodic Screen.Capture and Capture.TakePhoto every 30 play frames: asynchronous readback with zero GPU or readback waits in play
    with temp_dir("async-capture") as tmp:
        cap_data, _ = play("async-capture", extra_env={"JAGE_TESTGAME_CAPTURE_DIR": str(tmp)}, hook="async-capture-in-play", frames=420)
        cap_play = cap_data["play"]
        summary_path = pathlib.Path(tmp) / "summary.txt"
        assert summary_path.is_file(), f"missing capture summary in {tmp}"
        kv = dict(line.split("=", 1) for line in summary_path.read_text(encoding="utf-8").splitlines() if "=" in line)
        pngs = sorted(pathlib.Path(tmp).glob("photo-*.png"))
        print(f"async capture in play: {cap_play['frames']} play frames, {cap_play['gpu_waits']} gpu waits, {cap_play['readback_waits']} readback waits, "
              f"screen_ok={kv.get('screen_ok')} photo_ok={kv.get('photo_ok')} pngs={len(pngs)} ({kv.get('last_w')}x{kv.get('last_h')})")
        assert cap_play["frames"] > 150, cap_play
        assert cap_play["gpu_waits"] == 0 and cap_play["gpu_wait_frames"] == [] and cap_play["readback_waits"] == 0, cap_play
        assert int(kv.get("screen_ok", "0")) >= 5 and int(kv.get("screen_err", "0")) == 0, kv
        assert int(kv.get("photo_ok", "0")) >= 5 and int(kv.get("photo_err", "0")) == 0, kv
        assert len(pngs) >= 5 and all(p.stat().st_size > 100 for p in pngs), pngs
        assert int(kv.get("last_w", "0")) == 640 and int(kv.get("last_h", "0")) == 360 and int(kv.get("last_bytes", "0")) == 640 * 360 * 4, kv
finally:
    work_scope.close()
