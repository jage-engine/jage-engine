"""Derived TerrainLit arrays, StreamedTerrain terrain.layers.json, and off-frame Skybox/Volume/ReflectionProbe
in a built read-only client: cold and warm builds plus cold and warm wall-clock runs.

streamed_terrain.py <jage> <project> <assembly> <client dir>: builds into <client dir> and checks everything but the frame budget.
streamed_terrain.py --frames <jage> <client dir>: the frame budget of the wall-clock runs, printed; judged by the timing rule (manual 02) only
with JAGE_FRAME_BUDGET_ASSERT=1, which the nightly's macos-noexcept sets."""
import json
import os
import pathlib
import shutil
import stat
import struct
import subprocess
import sys
import zlib

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from project_copy import copy_project  # noqa: E402
import shader_seed  # noqa: E402
from test_temp import temp_dir  # noqa: E402


def make_png(width, height, seed, normal=False):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    r0 = bytearray(1 + width * 4)
    r1 = bytearray(1 + width * 4)
    for x in range(width):
        off = 1 + x * 4
        if normal:
            r0[off] = 120 + ((x + seed) & 15)
            r0[off + 1] = 120 + (((x >> 1) + seed * 3) & 15)
            r0[off + 2] = 255
            r0[off + 3] = 255
            r1[off] = 122 + ((x + seed) & 13)
            r1[off + 1] = 118 + (((x >> 1) + seed * 5) & 15)
            r1[off + 2] = 255
            r1[off + 3] = 255
        else:
            r0[off] = (seed * 37 + (x * 3)) & 255
            r0[off + 1] = (seed * 73 + (x >> 2)) & 255
            r0[off + 2] = (seed * 113 + ((x * 5) >> 1)) & 255
            r0[off + 3] = 255
            r1[off] = (seed * 53 + ((x * 7) >> 1)) & 255
            r1[off + 1] = (seed * 19 + (x * 2)) & 255
            r1[off + 2] = (seed * 97 + (x >> 1)) & 255
            r1[off + 3] = 255
    half = height // 2
    raw = bytes(r0) * half + bytes(r1) * (height - half)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 1)) + chunk(b"IEND", b"")


def pad4(buf, fill=b"\x00"):
    rem = len(buf) & 3
    return buf + (fill * (4 - rem) if rem else b"")


def write_quad_glb(path):
    verts = [(-2.0, 0.0, -2.0), (2.0, 0.0, -2.0), (2.0, 0.0, 2.0), (-2.0, 0.0, 2.0)]
    norms = [(0.0, 1.0, 0.0)] * 4
    uvs = [(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0)]
    indices = [0, 2, 1, 0, 3, 2]
    parts = []
    bvs = []

    def add_view(raw, target=None):
        rp = pad4(raw)
        off = sum(len(p) for p in parts)
        parts.append(rp)
        bv = {"buffer": 0, "byteOffset": off, "byteLength": len(raw)}
        if target is not None:
            bv["target"] = target
        bvs.append(bv)
        return len(bvs) - 1

    vp = add_view(b"".join(struct.pack("<3f", *v) for v in verts), 34962)
    vn = add_view(b"".join(struct.pack("<3f", *n) for n in norms), 34962)
    vu = add_view(b"".join(struct.pack("<2f", *u) for u in uvs), 34962)
    vi = add_view(b"".join(struct.pack("<H", i) for i in indices), 34963)
    blob = b"".join(parts)
    doc = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"name": "patch", "mesh": 0}],
        "meshes": [{"name": "patch", "primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}, "indices": 3}]}],
        "accessors": [
            {"bufferView": vp, "componentType": 5126, "count": 4, "type": "VEC3", "min": [-2.0, 0.0, -2.0], "max": [2.0, 0.0, 2.0]},
            {"bufferView": vn, "componentType": 5126, "count": 4, "type": "VEC3"},
            {"bufferView": vu, "componentType": 5126, "count": 4, "type": "VEC2"},
            {"bufferView": vi, "componentType": 5123, "count": 6, "type": "SCALAR"},
        ],
        "bufferViews": bvs,
        "buffers": [{"byteLength": len(blob)}],
    }
    jb = pad4(json.dumps(doc, separators=(",", ":")).encode("utf-8"), b" ")
    bb = pad4(blob, b"\x00")
    total = 12 + 8 + len(jb) + 8 + len(bb)
    with open(path, "wb") as f:
        f.write(struct.pack("<3I", 0x46546C67, 2, total)
                + struct.pack("<2I", len(jb), 0x4E4F534A) + jb
                + struct.pack("<2I", len(bb), 0x004E4942) + bb)


def find_built_player(out_dir):
    for root, _, files in os.walk(out_dir):
        for fn in files:
            if fn in ("jage-player", "jage-player.exe", "JAGE Test Game", "JAGE Test Game.exe"):
                p = os.path.join(root, fn)
                if os.access(p, os.X_OK):
                    return p
    raise RuntimeError(f"built player executable not found under {out_dir}")


def chmod_tree(path, writable):
    if sys.platform == "win32":
        return
    for root, dirs, files in os.walk(path, topdown=writable):
        for name in files + dirs:
            p = os.path.join(root, name)
            if os.path.islink(p):
                continue
            st = os.stat(p).st_mode
            os.chmod(p, (st | stat.S_IWUSR) if writable else (st & ~(stat.S_IWUSR | stat.S_IWGRP | stat.S_IWOTH)))
    st = os.stat(path).st_mode
    os.chmod(path, (st | stat.S_IWUSR) if writable else (st & ~(stat.S_IWUSR | stat.S_IWGRP | stat.S_IWOTH)))


def run_player(player_exe, home_dir, report_path, summary_path, stream_world=True, extra_env=None):
    env = dict(os.environ, **(extra_env or {}),
               HOME=home_dir, XDG_CACHE_HOME=home_dir, LOCALAPPDATA=home_dir, APPDATA=home_dir,
               JAGE_USER_CACHE_DIR=home_dir, JAGE_USER_DATA_DIR=home_dir,
               JAGE_TESTGAME_HOOK="prefab-in-play",
               JAGE_TESTGAME_PREFAB_PATH="prefabs/JoinShip",
               JAGE_TESTGAME_PREFAB_FIXED="0",
               JAGE_TESTGAME_PREFAB_SUMMARY=summary_path)
    cmd = [player_exe, "--splash", "--offscreen", "--size", "640x360", "--low-dpi",
           "--startup-report", report_path, "--frames", "40000"]
    if stream_world:
        cmd += ["--stream", "world"]
    res = subprocess.run(cmd, env=env, cwd=home_dir, capture_output=True, text=True, timeout=240)
    assert res.returncode == 0, (res.returncode, res.stdout[-1500:], res.stderr[-1500:])
    with open(report_path, encoding="utf-8") as f:
        rep = json.load(f)
    summary = {}
    if os.path.isfile(summary_path):
        for line in pathlib.Path(summary_path).read_text(encoding="utf-8").splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                summary[k] = v
    return rep, summary, res.stdout + res.stderr


def wall_runs(player_exe, home_dir):
    """A cold and a warm wall-clock run of the built client from an empty cache; every check but the frame budget is asserted."""
    os.makedirs(home_dir, exist_ok=True)
    rep_cold, sum_cold, _ = run_player(player_exe, home_dir, os.path.join(home_dir, "cold.json"), os.path.join(home_dir, "cold.txt"))
    pc = rep_cold["play"]
    first_cold = rep_cold.get("milestones", {}).get("first_frame_presented_ms", -1.0)
    print(f"built cold wall: first_frame_ms={first_cold} frames={pc['frames']} longest_ms={pc['longest_frame_ms']:.2f} longest_frame={pc['longest_frame']} "
          f"budget_ms={pc['frame_budget_ms']:.2f} over_budget={pc['frames_over_budget']} "
          f"mips_built={pc['mips_built']} gpu_waits={pc['gpu_waits']} "
          f"async_binds={pc['prefab_binds_async']} upload_frames={pc['prefab_upload_frames']} "
          f"impostors={pc['impostors_bound']} prefab_frame={pc['prefab_shown_frame']} "
          f"bake_frames={pc['environment_bake_frames']} bake_work_peak={pc['environment_bake_work_peak']} summary={sum_cold}")
    assert pc["frames"] >= 20, pc
    assert pc["mips_built"] == 0, pc
    assert pc["gpu_waits"] == 0, pc
    assert pc["prefab_binds_async"] >= 1 and pc["prefab_upload_frames"] >= 1, pc
    assert pc["impostors_bound"] >= 1 and pc["prefab_shown_frame"] >= 1, pc
    assert sum_cold.get("became_ready") == "1", sum_cold
    # the prefab's skybox bakes spread over the frames after it: none of them records more than a frame's work
    assert pc["environment_bake_frames"] > 3 and 0 < pc["environment_bake_work_peak"] <= pc["environment_bake_work_budget"], pc

    rep_warm, sum_warm, _ = run_player(player_exe, home_dir, os.path.join(home_dir, "warm.json"), os.path.join(home_dir, "warm.txt"))
    pw = rep_warm["play"]
    first_warm = rep_warm.get("milestones", {}).get("first_frame_presented_ms", -1.0)
    print(f"built warm wall: first_frame_ms={first_warm} frames={pw['frames']} longest_ms={pw['longest_frame_ms']:.2f} longest_frame={pw['longest_frame']} "
          f"budget_ms={pw['frame_budget_ms']:.2f} over_budget={pw['frames_over_budget']} "
          f"mips_built={pw['mips_built']} gpu_waits={pw['gpu_waits']} "
          f"async_binds={pw['prefab_binds_async']} upload_frames={pw['prefab_upload_frames']} "
          f"impostors={pw['impostors_bound']} prefab_frame={pw['prefab_shown_frame']} "
          f"bake_frames={pw['environment_bake_frames']} bake_work_peak={pw['environment_bake_work_peak']} summary={sum_warm}")
    assert pw["frames"] >= 20 and pw["mips_built"] == 0 and pw["gpu_waits"] == 0, pw
    assert pw["impostors_bound"] >= 1 and pw["prefab_shown_frame"] >= 1, pw
    assert sum_warm.get("became_ready") == "1", sum_warm
    assert pw["environment_bake_frames"] > 3 and 0 < pw["environment_bake_work_peak"] <= pw["environment_bake_work_budget"], pw
    return pc["frames_over_budget"] + pw["frames_over_budget"]


def judge_frames(cli, client):
    """No frame of either run over the budget; a miss waits for a calm machine (jage timing-calm) and runs both again, two misses fail."""
    asserted = os.environ.get("JAGE_TIMING_ASSERT", "1") != "0" and os.environ.get("JAGE_FRAME_BUDGET_ASSERT") == "1"
    player_exe = find_built_player(client)
    chmod_tree(client, writable=False)
    try:
        with temp_dir("streamed-terrain-frames") as tmp:
            over = wall_runs(player_exe, os.path.join(tmp, "home-1"))
            if over == 0:
                print("timing player.streamed_terrain frames: none over the budget: held")
                return
            if not asserted:
                print(f"timing player.streamed_terrain frames: {over} over the budget, reported only (asserted with JAGE_FRAME_BUDGET_ASSERT=1 and JAGE_TIMING_ASSERT not 0)")
                return
            calm = subprocess.run([cli, "timing-calm"], capture_output=True, text=True, timeout=120)
            assert calm.returncode == 0, (calm.returncode, calm.stdout, calm.stderr)
            print(f"timing player.streamed_terrain frames: {over} over the budget, {(calm.stdout + calm.stderr).strip()}, measuring again")
            again = wall_runs(player_exe, os.path.join(tmp, "home-2"))
            print(f"timing player.streamed_terrain frames: second measurement {again} over the budget: {'held' if again == 0 else 'over the budget again'}")
            assert again == 0, f"frames over the budget in two measurements: {over}, then {again}"
    finally:
        chmod_tree(client, writable=True)


def main():
    if len(sys.argv) >= 2 and sys.argv[1] == "--frames":
        if len(sys.argv) != 4:
            sys.exit("usage: streamed_terrain.py --frames <jage> <client dir>")
        judge_frames(sys.argv[2], sys.argv[3])
        return
    if len(sys.argv) != 5:
        sys.exit("usage: streamed_terrain.py <jage> <project> <assembly> <client dir>")
    cli, project, assembly, client = sys.argv[1:5]
    platform_name = "macos" if sys.platform == "darwin" else ("windows" if sys.platform == "win32" else "linux")
    with temp_dir("streamed-terrain") as tmp:
        proj = os.path.join(tmp, "project")
        copy_project(project, proj)

        # Generate a 2x2 streamed world with 129-sample terrain and 4 paint layers.
        gen_dir = os.path.join(tmp, "gen")
        gen = subprocess.run([
            cli, "scene", "generate", gen_dir, "--world", "2x2", "--cell", "64",
            "--distribution", "8,8,8,8", "--entities", "25",
            "--colliders", "4,4,4,4", "--collider-total", "13",
            "--terrain", "129", "--paint", "4",
        ], capture_output=True, text=True, timeout=120)
        assert gen.returncode == 0, (gen.returncode, gen.stdout, gen.stderr)
        copy_project(os.path.join(gen_dir, "scenes", "world"), os.path.join(proj, "scenes", "world"))

        assets_dir = os.path.join(proj, "assets")
        for sub in ("models", "materials", "textures", "volumes", "terrain_layers"):
            os.makedirs(os.path.join(assets_dir, sub), exist_ok=True)

        # StreamedTerrain 4-layer table (256x256 albedo + normal PNGs).
        tlayers = []
        for i in range(4):
            af = f"layer_{i}_albedo.png"
            nf = f"layer_{i}_normal.png"
            with open(os.path.join(assets_dir, "terrain_layers", af), "wb") as f:
                f.write(make_png(256, 256, 11 + i * 7, normal=False))
            with open(os.path.join(assets_dir, "terrain_layers", nf), "wb") as f:
                f.write(make_png(256, 256, 41 + i * 7, normal=True))
            tlayers.append({"index": i, "albedo": af, "normal": nf, "tile_size": 10.0})
        with open(os.path.join(assets_dir, "terrain_layers", "layers.json"), "w", encoding="utf-8") as f:
            json.dump({"layers": tlayers}, f)

        # TerrainLit material (4 layers 256x256 + control + holes), Skybox/6 Sided, Volume, ReflectionProbe, quad mesh.
        write_quad_glb(os.path.join(assets_dir, "models", "terrain_patch.glb"))
        tmat_tex = {}
        for i in range(4):
            with open(os.path.join(assets_dir, "textures", f"splat_{i}.png"), "wb") as f:
                f.write(make_png(256, 256, 71 + i * 9, normal=False))
            with open(os.path.join(assets_dir, "textures", f"norm_{i}.png"), "wb") as f:
                f.write(make_png(256, 256, 101 + i * 9, normal=True))
            tmat_tex[f"_Splat{i}"] = f"textures/splat_{i}.png"
            tmat_tex[f"_Normal{i}"] = f"textures/norm_{i}.png"
        with open(os.path.join(assets_dir, "textures", "ctrl.png"), "wb") as f:
            f.write(make_png(64, 64, 151, normal=False))
        with open(os.path.join(assets_dir, "textures", "holes.png"), "wb") as f:
            f.write(make_png(64, 64, 161, normal=False))
        tmat_tex["_Control"] = "textures/ctrl.png"
        tmat_tex["_TerrainHolesTexture"] = "textures/holes.png"
        with open(os.path.join(assets_dir, "materials", "terrain_patch.material.json"), "w", encoding="utf-8") as f:
            json.dump({
                "format": "jage-material", "version": 1, "shader": "TerrainLit",
                "properties": {"layers": [{}, {}, {}, {}]},
                "textures": tmat_tex,
            }, f)
        with open(os.path.join(assets_dir, "materials", "imp_lit.material.json"), "w", encoding="utf-8") as f:
            json.dump({
                "format": "jage-material", "version": 1, "shader": "Lit",
                "properties": {"_BaseColor": [0.25, 0.55, 0.3, 1.0]},
            }, f)

        sky_tex = {}
        for idx, (prop, face) in enumerate([
            ("pos_z", "front"), ("neg_z", "back"), ("neg_x", "left"),
            ("pos_x", "right"), ("pos_y", "up"), ("neg_y", "down"),
        ]):
            with open(os.path.join(assets_dir, "textures", f"sky_{face}.png"), "wb") as f:
                f.write(make_png(128, 128, 181 + idx * 5, normal=False))
            sky_tex[prop] = f"textures/sky_{face}.png"
        with open(os.path.join(assets_dir, "materials", "sky_six.skybox.json"), "w", encoding="utf-8") as f:
            json.dump({"format": "jage-material", "version": 1, "shader": "JAGE/FaceSky", "textures": sky_tex}, f)

        with open(os.path.join(assets_dir, "textures", "lens_dirt.png"), "wb") as f:
            f.write(make_png(64, 64, 211, normal=False))
        with open(os.path.join(assets_dir, "textures", "lut_strip.png"), "wb") as f:
            f.write(make_png(64, 64, 221, normal=False))
        with open(os.path.join(assets_dir, "textures", "probe_baked.png"), "wb") as f:
            f.write(make_png(64, 64, 231, normal=False))
        with open(os.path.join(assets_dir, "volumes", "grade.volume.json"), "w", encoding="utf-8") as f:
            json.dump({
                "format": "jage-volume-profile", "name": "grade",
                "effects": {
                    "Bloom": {"dirt_texture": {"override": True, "value": "textures/lens_dirt.png"}},
                    "ColorLookup": {"texture": {"override": True, "value": "textures/lut_strip.png"}},
                },
            }, f)

        # Register world document and streaming.client.terrain_layers in project.json.
        proj_json_path = os.path.join(proj, "project.json")
        with open(proj_json_path, encoding="utf-8") as f:
            pdoc = json.load(f)
        pdoc.setdefault("settings", {}).setdefault("streaming", {}).setdefault("client", {})["terrain_layers"] = "assets/terrain_layers/layers.json"
        pdoc["documents"].append({
            "name": "world", "kind": "world", "path": "scenes/world", "boot": False, "persistent": False,
        })

        scan = subprocess.run([cli, "assets", "scan", "--project", proj], capture_output=True, text=True, timeout=120)
        assert scan.returncode == 0, (scan.returncode, scan.stdout, scan.stderr)
        with open(os.path.join(proj, "assets.manifest.json"), encoding="utf-8") as f:
            manifest = json.load(f)
        by_path = {e["path"]: e for e in manifest["entries"]}

        def sub_id(asset_path, sub_name):
            for sa in by_path[asset_path].get("subassets", []):
                if sa["name"] == sub_name:
                    return sa["id"]
            return by_path[asset_path]["id"]

        mesh_id = sub_id("models/terrain_patch.glb", "mesh:patch")
        tmat_id = by_path["materials/terrain_patch.material.json"]["id"]
        imat_id = by_path["materials/imp_lit.material.json"]["id"]
        sky_id = by_path["materials/sky_six.skybox.json"]["id"]
        vol_id = by_path["volumes/grade.volume.json"]["id"]
        probe_id = by_path["textures/probe_baked.png"]["id"]

        # Create prefabs/JoinShip carrying TerrainLit, Impostor, Skybox/6 Sided, Volume, and ReflectionProbe.
        prefab_dir = os.path.join(proj, "prefabs", "JoinShip")
        obj_dir = os.path.join(prefab_dir, "objects")
        os.makedirs(obj_dir, exist_ok=True)
        objs = [
            ("aaaaab", "1520000000000002", "TerrainPatch", {
                "Transform": {"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]},
                "MeshRenderer": {"mesh": mesh_id, "material": tmat_id},
            }),
            ("aaaaaf", "1520000000000006", "ImpProp", {
                "Transform": {"position": [4.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]},
                "MeshRenderer": {"mesh": mesh_id, "material": imat_id},
                "Impostor": {"frames": 4, "frame_size": 16},
            }),
            ("aaaaac", "1520000000000003", "SkyEnv", {
                "Transform": {"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]},
                "Environment": {"skybox": sky_id},
            }),
            ("aaaaad", "1520000000000004", "GradeVol", {
                "Transform": {"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]},
                "Volume": {"profile": vol_id},
            }),
            ("aaaaae", "1520000000000005", "Probe", {
                "Transform": {"position": [0.0, 1.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]},
                "ReflectionProbe": {"baked_texture": probe_id},
            }),
        ]
        for lid, stable, name, comps in objs:
            with open(os.path.join(obj_dir, f"{lid}.json"), "w", encoding="utf-8") as f:
                json.dump({"id": lid, "stable": stable, "name": name, "components": comps, "children": []}, f)
        with open(os.path.join(obj_dir, "aaaaag.json"), "w", encoding="utf-8") as f:
            json.dump({
                "id": "aaaaag", "stable": "1520000000000001", "name": "TerrainPackRoot",
                "components": {"Transform": {"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]}},
                "children": [o[0] for o in objs],
            }, f)
        with open(os.path.join(prefab_dir, "scene.json"), "w", encoding="utf-8") as f:
            json.dump({
                "format": "jage-scene", "version": 1, "name": "JoinShip", "kind": "prefab",
                "singletons": {}, "objects": ["aaaaag"], "next_id": 7,
            }, f)
        pdoc["documents"].append({
            "name": "JoinShip", "kind": "prefab", "path": "prefabs/JoinShip", "boot": False, "persistent": False,
        })
        with open(proj_json_path, "w", encoding="utf-8") as f:
            json.dump(pdoc, f, indent=2)

        # Cold and warm builds.
        if os.path.isdir(client):
            chmod_tree(client, writable=True)
            shutil.rmtree(client)
        out_cold = client
        out_warm = os.path.join(tmp, "out-warm")
        shader_seed.take(proj, platform_name)
        b_cold = subprocess.run([cli, "build", proj, "--platform", platform_name, "--out", out_cold,
                                 "--assembly", assembly, "--development", "--coreclr", "--lock-wait", "600", "--json"],
                                capture_output=True, text=True, timeout=600)
        assert b_cold.returncode == 0, (b_cold.returncode, b_cold.stdout[-2000:], b_cold.stderr[-2000:])
        cold_bj = json.loads(b_cold.stdout)
        shader_seed.keep(proj, platform_name)

        b_warm = subprocess.run([cli, "build", proj, "--platform", platform_name, "--out", out_warm,
                                 "--assembly", assembly, "--development", "--coreclr", "--lock-wait", "600", "--json"],
                                capture_output=True, text=True, timeout=600)
        assert b_warm.returncode == 0, (b_warm.returncode, b_warm.stdout[-2000:], b_warm.stderr[-2000:])
        warm_bj = json.loads(b_warm.stdout)

        pack_bytes = sum(p.stat().st_size for p in pathlib.Path(out_cold).rglob("*.jagepack"))
        ct = cold_bj["textures"]
        wt = warm_bj["textures"]
        cold_derive_ms = cold_bj.get("stages", {}).get("derive", -1.0) * 1000.0
        warm_derive_ms = warm_bj.get("stages", {}).get("derive", -1.0) * 1000.0
        print(f"build cold: terrain_derived={ct['terrain_textures_derived']} terrain_cached={ct['terrain_textures_cached']} "
              f"blobs={ct['blobs']} derive_ms={cold_derive_ms:.1f} pack_bytes={pack_bytes}")
        print(f"build warm: terrain_derived={wt['terrain_textures_derived']} terrain_cached={wt['terrain_textures_cached']} "
              f"derive_ms={warm_derive_ms:.1f}")
        assert ct["terrain_textures_derived"] >= 18, ct
        assert wt["terrain_textures_cached"] >= 18 and wt["terrain_textures_derived"] == 0, wt

        player_exe = find_built_player(out_cold)
        chmod_tree(out_cold, writable=False)
        try:
            # the frame budget is judged alone in the run by player.streamed_terrain_frames on this client
            over = wall_runs(player_exe, os.path.join(tmp, "home"))
            print(f"frames over the budget beside the suite: {over}, reported only")
            # a wait in the upload step that shows the prefab is counted on that frame
            home = os.path.join(tmp, "home-wait")
            os.makedirs(home)
            rep, _, _ = run_player(player_exe, home, os.path.join(home, "wait.json"), os.path.join(home, "wait.txt"), extra_env={"JAGE_PLAYER_WAIT_AT_PREFAB": "1"})
            pf = rep["play"]
            print(f"injected wait at the prefab: prefab_frame={pf['prefab_shown_frame']} gpu_waits={pf['gpu_waits']} gpu_wait_frames={pf['gpu_wait_frames']}")
            assert pf["prefab_shown_frame"] >= 1 and pf["gpu_waits"] == 1, pf
            assert pf["gpu_wait_frames"] == [{"frame": pf["first_frame"] + pf["prefab_shown_frame"] - 1, "waits": 1}], pf
        finally:
            chmod_tree(out_cold, writable=True)


if __name__ == "__main__":
    main()
