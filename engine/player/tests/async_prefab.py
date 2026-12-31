"""Async prefab binding and derived model/graph textures in a built read-only client:
26 distinct meshes and 10 1024-2048 px textures (embedded GLB, external glTF, ShaderGraph normal map)
spawned as a prefab in play on the wall clock (cold and warm), behind a loading screen, and on a fixed clock.

async_prefab.py --build <jage> <project> <assembly> <graph> <client dir>: the project and its cold and warm builds (the fixture)
async_prefab.py <jage> <assembly> <client dir>: the runs of that client and project"""
import json
import os
import pathlib
import shutil
import stat
import struct
import re
import subprocess
import sys
import time
import zlib

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

# the steps share one deadline 60 s under the test's ctest TIMEOUT, so a slow step is named before ctest's kill
DEADLINE_S = 0.0
DEADLINE = 0.0
# a held case ends 60 updates after its release (the test game counts none under the splash or a loading screen), at no wall time
HELD = {"JAGE_TESTGAME_PREFAB_NOT_READY_FRAMES": "60", "JAGE_TESTGAME_PREFAB_NOT_READY_MS": "0"}


def bounded_run(step, cmd, bound_s, **kwargs):
    """subprocess.run with the step's bound cut to what is left of the deadline; a step past it fails naming itself."""
    budget = min(bound_s, DEADLINE - time.monotonic())
    assert budget > 0, f"{step}: the test's {DEADLINE_S:.0f} s were spent before this step"
    print(f"step {step}: start")
    start = time.monotonic()
    try:
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=budget, **kwargs)
    except subprocess.TimeoutExpired as e:
        out = e.stdout or ""
        out = out.decode("utf-8", "replace") if isinstance(out, bytes) else out
        raise AssertionError(f"{step}: no exit within {budget:.0f} s (its bound {bound_s} s, the deadline's rest): {out[-1500:]}") from None
    print(f"step {step}: {time.monotonic() - start:.1f} s")
    return res


def make_png(width, height, seed):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    # Build two distinct scanlines so each texture has non-trivial detail and a unique content hash while staying fast.
    r0 = bytearray(1 + width * 4)
    r1 = bytearray(1 + width * 4)
    for x in range(width):
        off = 1 + x * 4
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


def make_normal_png(width, height, seed):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    row = bytearray(1 + width * 4)
    for x in range(width):
        off = 1 + x * 4
        row[off] = 120 + ((x + seed) & 15)
        row[off + 1] = 120 + (((x >> 1) + seed * 3) & 15)
        row[off + 2] = 255
        row[off + 3] = 255
    raw = bytes(row) * height
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 1)) + chunk(b"IEND", b"")


def pad4(buf, fill=b"\x00"):
    rem = len(buf) & 3
    return buf + (fill * (4 - rem) if rem else b"")


def build_gltf_bundle(mesh_names, materials_spec, embedded_pngs=None, external_uris=None):
    """Build a valid glTF 2.0 JSON + binary buffer with distinct box meshes and materials."""
    bin_parts = []
    buffer_views = []
    accessors = []
    meshes = []
    nodes = []

    def add_view(raw, target=None):
        raw_p = pad4(raw)
        offset = sum(len(p) for p in bin_parts)
        bin_parts.append(raw_p)
        bv = {"buffer": 0, "byteOffset": offset, "byteLength": len(raw)}
        if target is not None:
            bv["target"] = target
        idx = len(buffer_views)
        buffer_views.append(bv)
        return idx

    # Distinct unit-scale quads/prisms per mesh name so every sub-asset mesh has unique geometry.
    for m_idx, m_name in enumerate(mesh_names):
        dx = (m_idx % 6) * 0.4 - 1.0
        dy = (m_idx // 6) * 0.4 - 0.5
        s = 0.25 + (m_idx % 3) * 0.05
        verts = [
            (dx - s, dy - s, 0.0), (dx + s, dy - s, 0.0), (dx + s, dy + s, 0.0), (dx - s, dy + s, 0.0),
            (dx - s, dy - s, s), (dx + s, dy - s, s), (dx + s, dy + s, s), (dx - s, dy + s, s),
        ]
        norms = [(0.0, 0.0, -1.0)] * 4 + [(0.0, 0.0, 1.0)] * 4
        uvs = [(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0)] * 2
        indices = [0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4, 2, 3, 7, 2, 7, 6]
        pos_bytes = b"".join(struct.pack("<3f", *v) for v in verts)
        nrm_bytes = b"".join(struct.pack("<3f", *v) for v in norms)
        uv_bytes = b"".join(struct.pack("<2f", *v) for v in uvs)
        idx_bytes = b"".join(struct.pack("<H", i) for i in indices)

        v_pos = add_view(pos_bytes, 34962)
        v_nrm = add_view(nrm_bytes, 34962)
        v_uv = add_view(uv_bytes, 34962)
        v_idx = add_view(idx_bytes, 34963)

        lo = [min(v[c] for v in verts) for c in range(3)]
        hi = [max(v[c] for v in verts) for c in range(3)]
        a_pos = len(accessors)
        accessors.append({"bufferView": v_pos, "componentType": 5126, "count": len(verts), "type": "VEC3", "min": lo, "max": hi})
        a_nrm = len(accessors)
        accessors.append({"bufferView": v_nrm, "componentType": 5126, "count": len(norms), "type": "VEC3"})
        a_uv = len(accessors)
        accessors.append({"bufferView": v_uv, "componentType": 5126, "count": len(uvs), "type": "VEC2"})
        a_idx = len(accessors)
        accessors.append({"bufferView": v_idx, "componentType": 5123, "count": len(indices), "type": "SCALAR"})

        mat_idx = m_idx % len(materials_spec)
        meshes.append({
            "name": m_name,
            "primitives": [{
                "attributes": {"POSITION": a_pos, "NORMAL": a_nrm, "TEXCOORD_0": a_uv},
                "indices": a_idx,
                "material": mat_idx,
            }],
        })
        nodes.append({"name": m_name, "mesh": len(meshes) - 1})

    images = []
    textures = []
    if embedded_pngs:
        for png in embedded_pngs:
            bv = add_view(png)
            images.append({"bufferView": bv, "mimeType": "image/png"})
            textures.append({"source": len(images) - 1})
    if external_uris:
        for uri in external_uris:
            images.append({"uri": uri})
            textures.append({"source": len(images) - 1})

    bin_blob = b"".join(bin_parts)
    doc = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": list(range(len(nodes)))}],
        "nodes": nodes,
        "meshes": meshes,
        "materials": materials_spec,
        "textures": textures,
        "images": images,
        "accessors": accessors,
        "bufferViews": buffer_views,
        "buffers": [{"byteLength": len(bin_blob)}],
    }
    return doc, bin_blob


def write_glb(path, doc, bin_blob):
    json_bytes = pad4(json.dumps(doc, separators=(",", ":")).encode("utf-8"), b" ")
    bin_bytes = pad4(bin_blob, b"\x00")
    total = 12 + 8 + len(json_bytes) + 8 + len(bin_bytes)
    header = struct.pack("<3I", 0x46546C67, 2, total)
    chunk0 = struct.pack("<2I", len(json_bytes), 0x4E4F534A) + json_bytes
    chunk1 = struct.pack("<2I", len(bin_bytes), 0x004E4942) + bin_bytes
    with open(path, "wb") as f:
        f.write(header + chunk0 + chunk1)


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


def run_player(player_exe, home_dir, hook, report_path, summary_path, wall=True, extra_args=None, zones_path=None, extra_env=None):
    env = dict(os.environ,
               HOME=home_dir, XDG_CACHE_HOME=home_dir, LOCALAPPDATA=home_dir, APPDATA=home_dir,
               JAGE_USER_CACHE_DIR=home_dir, JAGE_USER_DATA_DIR=home_dir,
               JAGE_TESTGAME_HOOK=hook,
               JAGE_TESTGAME_PREFAB_PATH="prefabs/JoinShip",
               JAGE_TESTGAME_PREFAB_FIXED="0" if wall else "1",
               JAGE_TESTGAME_PREFAB_SUMMARY=summary_path,
               JAGE_SCHEMA_READ_CHECK="1")
    env.update(extra_env or {})
    # a list is a command line of its own (jage play of the project), a path the built player
    cmd = (list(player_exe) if isinstance(player_exe, list) else [player_exe, "--offscreen"]) + ["--splash", "--size", "640x360", "--low-dpi",
                                                                                                 "--startup-report", report_path]
    if zones_path:
        cmd += ["--zones", zones_path]
    if wall:
        cmd += ["--frames", "40000"]
    else:
        cmd += ["--fixed-hz", "60", "--frames", "400"]
    if extra_args:
        cmd += list(extra_args)
    res = bounded_run(f"{hook} ({os.path.basename(report_path)})", cmd, 240, env=env, cwd=home_dir)
    assert res.returncode == 0, (hook, res.returncode, res.stdout[-1500:], res.stderr[-1500:])
    # the read check is on: no thread of the player read a schema definition outside a scope
    unscoped = [line for line in (res.stdout + res.stderr).splitlines() if "outside a read scope" in line]
    assert not unscoped, (hook, unscoped)
    with open(report_path, encoding="utf-8") as f:
        rep = json.load(f)
    summary = {}
    if os.path.isfile(summary_path):
        for line in pathlib.Path(summary_path).read_text(encoding="utf-8").splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                summary[k] = v
    zones = None
    if zones_path and os.path.isfile(zones_path):
        with open(zones_path, encoding="utf-8") as f:
            zones = json.load(f)
    return rep, summary, zones, res.stdout + res.stderr


def platform_name():
    return "macos" if sys.platform == "darwin" else ("windows" if sys.platform == "win32" else "linux")


def build_client(cli, project, assembly, graph_fixture, client):
    """The fixture: the project in <client>/project, its cold build in <client>/out-cold, the ids the runs assign in <client>/ids.json."""
    if os.path.isdir(client):
        chmod_tree(client, writable=True)
        shutil.rmtree(client)
    os.makedirs(client)
    with temp_dir("async-prefab-build") as tmp:
        proj = os.path.join(client, "project")
        copy_project(project, proj)
        assets_dir = os.path.join(proj, "assets")
        os.makedirs(os.path.join(assets_dir, "models"), exist_ok=True)
        os.makedirs(os.path.join(assets_dir, "textures"), exist_ok=True)
        os.makedirs(os.path.join(assets_dir, "materials"), exist_ok=True)

        # 1. Model A (GLB): 16 distinct meshes + 4 embedded 1024x1024 PNG textures (base, normal, metallicRoughness, emissive)
        hull_pngs = [
            make_png(1024, 1024, 11),
            make_normal_png(1024, 1024, 12),
            make_png(1024, 1024, 13),
            make_png(1024, 1024, 14),
        ]
        hull_mats = [
            {
                "name": "HullOak",
                "pbrMetallicRoughness": {
                    "baseColorTexture": {"index": 0},
                    "metallicRoughnessTexture": {"index": 2},
                    "metallicFactor": 0.2,
                    "roughnessFactor": 0.7,
                },
                "normalTexture": {"index": 1},
            },
            {
                "name": "HullBrass",
                "pbrMetallicRoughness": {
                    "baseColorTexture": {"index": 0},
                    "metallicFactor": 0.8,
                    "roughnessFactor": 0.35,
                },
                "emissiveTexture": {"index": 3},
                "emissiveFactor": [0.4, 0.3, 0.1],
            },
        ]
        doc_hull, bin_hull = build_gltf_bundle([f"hull_{i:02d}" for i in range(16)], hull_mats, embedded_pngs=hull_pngs)
        write_glb(os.path.join(assets_dir, "models", "join_hull.glb"), doc_hull, bin_hull)

        # 2. Model B (GLB): 6 distinct meshes + 2 embedded 1024x1024 PNG textures (base, normal)
        rig_pngs = [make_png(1024, 1024, 21), make_normal_png(1024, 1024, 22)]
        rig_mats = [{
            "name": "RigRope",
            "pbrMetallicRoughness": {"baseColorTexture": {"index": 0}, "metallicFactor": 0.0, "roughnessFactor": 0.9},
            "normalTexture": {"index": 1},
        }]
        doc_rig, bin_rig = build_gltf_bundle([f"rig_{i:02d}" for i in range(6)], rig_mats, embedded_pngs=rig_pngs)
        write_glb(os.path.join(assets_dir, "models", "join_rig.glb"), doc_rig, bin_rig)

        # 3. Model C (external glTF): 4 distinct meshes + 2 external 1024x1024 PNG textures
        with open(os.path.join(assets_dir, "textures", "prop_albedo.png"), "wb") as f:
            f.write(make_png(1024, 1024, 31))
        with open(os.path.join(assets_dir, "textures", "prop_normal.png"), "wb") as f:
            f.write(make_normal_png(1024, 1024, 32))
        prop_mats = [{
            "name": "PropCrate",
            "pbrMetallicRoughness": {"baseColorTexture": {"index": 0}, "metallicFactor": 0.1, "roughnessFactor": 0.8},
            "normalTexture": {"index": 1},
        }]
        doc_props, bin_props = build_gltf_bundle([f"prop_{i:02d}" for i in range(4)], prop_mats,
                                                 external_uris=["../textures/prop_albedo.png", "../textures/prop_normal.png"])
        doc_props["buffers"][0]["uri"] = "join_props.bin"
        with open(os.path.join(assets_dir, "models", "join_props.bin"), "wb") as f:
            f.write(bin_props)
        with open(os.path.join(assets_dir, "models", "join_props.gltf"), "w", encoding="utf-8") as f:
            json.dump(doc_props, f)

        # 4. Standalone ShaderGraph material with 2048x2048 normal map + standalone Lit material with 1024x1024 albedo (= 10 textures total)
        with open(os.path.join(assets_dir, "textures", "sail_bump_2k.png"), "wb") as f:
            f.write(make_normal_png(2048, 2048, 41))
        with open(os.path.join(assets_dir, "textures", "sail_albedo.png"), "wb") as f:
            f.write(make_png(1024, 1024, 42))
        shutil.copyfile(graph_fixture, os.path.join(assets_dir, "materials", "panel.shadergraph.json"))
        with open(os.path.join(assets_dir, "materials", "join_sail.material.json"), "w", encoding="utf-8") as f:
            json.dump({
                "format": "jage-material",
                "version": 2,
                "name": "JoinSail",
                "shader": "ShaderGraph",
                "graph": "materials/panel.shadergraph.json",
                "textures": {"_BaseNormal": "textures/sail_bump_2k.png"},
                "properties": {},
            }, f)
        with open(os.path.join(assets_dir, "materials", "join_banner.material.json"), "w", encoding="utf-8") as f:
            json.dump({
                "format": "jage-material",
                "version": 1,
                "shader": "Lit",
                "textures": {"_BaseMap": "textures/sail_albedo.png"},
            }, f)

        # Scan assets to get stable IDs for all 26 meshes and their materials.
        scan = bounded_run("assets scan", [cli, "assets", "scan", "--project", proj], 120)
        assert scan.returncode == 0, (scan.returncode, scan.stdout[-1000:], scan.stderr[-1000:])
        with open(os.path.join(proj, "assets.manifest.json"), encoding="utf-8") as f:
            manifest = json.load(f)

        by_path = {e["path"]: e for e in manifest["entries"]}
        def sub_id(model_path, sub_name):
            for s in by_path[model_path].get("subassets", []):
                if s["name"] == sub_name:
                    return s["id"]
            raise KeyError((model_path, sub_name))

        mat_hull_oak = sub_id("models/join_hull.glb", "material:HullOak")
        mat_hull_brass = sub_id("models/join_hull.glb", "material:HullBrass")
        mat_rig = sub_id("models/join_rig.glb", "material:RigRope")
        mat_prop = sub_id("models/join_props.gltf", "material:PropCrate")
        mat_sail = by_path["materials/join_sail.material.json"]["id"]
        mat_banner = by_path["materials/join_banner.material.json"]["id"]

        # Author prefabs/JoinShip with 26 child MeshRenderers (26 distinct meshes across all 10 textures) + 1 Mesh Collider.
        prefab_dir = os.path.join(proj, "prefabs", "JoinShip")
        obj_dir = os.path.join(prefab_dir, "objects")
        os.makedirs(obj_dir, exist_ok=True)
        child_specs = []
        for i in range(16):
            mid = sub_id("models/join_hull.glb", f"mesh:hull_{i:02d}")
            mat = mat_hull_oak if (i % 2 == 0) else mat_hull_brass
            if i == 14:
                mat = mat_sail
            elif i == 15:
                mat = mat_banner
            child_specs.append((f"Hull_{i:02d}", mid, mat, i == 0))
        for i in range(6):
            child_specs.append((f"Rig_{i:02d}", sub_id("models/join_rig.glb", f"mesh:rig_{i:02d}"), mat_rig, False))
        for i in range(4):
            child_specs.append((f"Prop_{i:02d}", sub_id("models/join_props.gltf", f"mesh:prop_{i:02d}"), mat_prop, False))
        assert len(child_specs) == 26

        def local_id(n):
            alpha = "abcdefghijklmnopqrstuvwxyz"
            out = []
            for _ in range(6):
                out.append(alpha[n % 26])
                n //= 26
            return "".join(reversed(out))

        child_ids = []
        for idx, (cname, mesh_id, mat_id, with_col) in enumerate(child_specs):
            lid = local_id(idx + 2)
            child_ids.append(lid)
            comps = {
                "Transform": {
                    "position": [(idx % 6) * 1.2 - 3.0, (idx // 6) * 1.2 - 2.0, 0.0],
                    "rotation": [0.0, 0.0, 0.0, 1.0],
                    "scale": [1.0, 1.0, 1.0],
                },
                "MeshRenderer": {"mesh": mesh_id, "material": mat_id},
            }
            if with_col:
                comps["Collider"] = {"shape": "Mesh", "mesh": mesh_id}
            with open(os.path.join(obj_dir, f"{lid}.json"), "w", encoding="utf-8") as f:
                json.dump({
                    "id": lid,
                    "stable": f"140300000000{idx + 2:04x}",
                    "name": cname,
                    "components": comps,
                    "children": [],
                }, f)

        root_id = local_id(1)
        with open(os.path.join(obj_dir, f"{root_id}.json"), "w", encoding="utf-8") as f:
            json.dump({
                "id": root_id,
                "stable": "1403000000000001",
                "name": "JoinShipRoot",
                "components": {
                    "Transform": {"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]},
                },
                "children": child_ids,
            }, f)
        with open(os.path.join(prefab_dir, "scene.json"), "w", encoding="utf-8") as f:
            json.dump({
                "format": "jage-scene",
                "version": 1,
                "name": "JoinShip",
                "kind": "prefab",
                "singletons": {},
                "objects": [root_id],
                "next_id": len(child_specs) + 2,
            }, f)

        proj_json_path = os.path.join(proj, "project.json")
        with open(proj_json_path, encoding="utf-8") as f:
            pdoc = json.load(f)
        pdoc["documents"].append({
            "name": "JoinShip",
            "kind": "prefab",
            "path": "prefabs/JoinShip",
            "boot": False,
            "persistent": False,
        })
        with open(proj_json_path, "w", encoding="utf-8") as f:
            json.dump(pdoc, f, indent=2)

        # Build client twice: cold derive and warm cached derive.
        out_cold = os.path.join(client, "out-cold")
        out_warm = os.path.join(tmp, "out-warm")
        b_cold = bounded_run("build cold", [cli, "build", proj, "--platform", platform_name(), "--out", out_cold,
                                            "--assembly", assembly, "--development", "--coreclr", "--lock-wait", "600", "--json"], 1200)
        assert b_cold.returncode == 0, (b_cold.returncode, b_cold.stdout[-2000:], b_cold.stderr[-2000:])
        cold_bj = json.loads(b_cold.stdout)

        b_warm = bounded_run("build warm", [cli, "build", proj, "--platform", platform_name(), "--out", out_warm,
                                            "--assembly", assembly, "--development", "--coreclr", "--lock-wait", "600", "--json"], 600)
        assert b_warm.returncode == 0, (b_warm.returncode, b_warm.stdout[-2000:], b_warm.stderr[-2000:])
        warm_bj = json.loads(b_warm.stdout)

        pack_bytes = sum(p.stat().st_size for p in pathlib.Path(out_cold).rglob("*.jagepack"))
        ct = cold_bj["textures"]
        wt = warm_bj["textures"]
        cold_derive_ms = cold_bj.get("stages", {}).get("derive", -1.0) * 1000.0
        warm_derive_ms = warm_bj.get("stages", {}).get("derive", -1.0) * 1000.0
        print(f"build cold: model_derived={ct['model_textures_derived']} model_cached={ct['model_textures_cached']} "
              f"stripped_bytes={ct['model_images_stripped_bytes']} blobs={ct['blobs']} derive_ms={cold_derive_ms:.1f} pack_bytes={pack_bytes}")
        print(f"build warm: model_derived={wt['model_textures_derived']} model_cached={wt['model_textures_cached']} "
              f"derive_ms={warm_derive_ms:.1f}")
        for name, bj in (("cold", cold_bj), ("warm", warm_bj)):
            print(f"build {name} stages: " + " ".join(f"{k}={v:.1f}s" for k, v in bj.get("stages", {}).items()))
        assert ct["model_textures_derived"] >= 8, ct
        assert ct["model_images_stripped_bytes"] > 0, ct
        assert wt["model_textures_cached"] >= 8, wt
        find_built_player(out_cold)
        ids = {"mat_hull_oak": mat_hull_oak, "mat_rig": mat_rig, "mat_prop": mat_prop, "mat_banner": mat_banner,
               "meshes": [sub_id("models/join_hull.glb", "mesh:hull_02"), sub_id("models/join_hull.glb", "mesh:hull_04"),
                          sub_id("models/join_rig.glb", "mesh:rig_00"), sub_id("models/join_rig.glb", "mesh:rig_01"),
                          sub_id("models/join_props.gltf", "mesh:prop_00"), sub_id("models/join_props.gltf", "mesh:prop_01"),
                          sub_id("models/join_hull.glb", "mesh:hull_15")]}
        with open(os.path.join(client, "ids.json"), "w", encoding="utf-8") as f:
            json.dump(ids, f)


def run_client(cli, assembly, client):
    """Cases 1 to 6b on the fixture's read-only built client, with a user cache of their own."""
    _ = (cli, assembly)
    out_cold = os.path.join(client, "out-cold")
    with open(os.path.join(client, "ids.json"), encoding="utf-8") as f:
        ids = json.load(f)
    mat_hull_oak, mat_rig, mat_prop, mat_banner = ids["mat_hull_oak"], ids["mat_rig"], ids["mat_prop"], ids["mat_banner"]
    player_exe = find_built_player(out_cold)
    chmod_tree(out_cold, writable=False)
    with temp_dir("async-prefab") as tmp:
        try:
            home_dir = os.path.join(tmp, "home")
            os.makedirs(home_dir, exist_ok=True)

            # 1. Cold wall-clock run on read-only built client (unscreened join spawn). A limit of one update: the wait for the bind
            # ends at the hook's wall time, never at a count of updates, which a fast machine runs through before the bind is done.
            rep_cold, sum_cold, zones_cold, _ = run_player(
                player_exe, home_dir, "prefab-in-play",
                os.path.join(tmp, "cold.json"), os.path.join(tmp, "cold.txt"),
                wall=True, zones_path=os.path.join(tmp, "cold-zones.json"), extra_env={"JAGE_TESTGAME_PREFAB_NOT_READY_FRAMES": "1"})
            if zones_cold:
                for z in zones_cold.get("zones", []):
                    if "bind-prefab-meshes" in z.get("path", "") or "bind-prefab-meshes" in z.get("name", ""):
                        print("zone:", z)
            pc = rep_cold["play"]
            print(f"built cold wall: frames={pc['frames']} longest_ms={pc['longest_frame_ms']:.2f} "
                  f"budget_ms={pc['frame_budget_ms']:.2f} over_budget={pc['frames_over_budget']} "
                  f"mips_built={pc['mips_built']} gpu_waits={pc['gpu_waits']} "
                  f"async_binds={pc['prefab_binds_async']} upload_frames={pc['prefab_upload_frames']} "
                  f"hurry_ms={pc['prefab_hurry_ms']:.2f} derived={pc['textures_derived']} decoded={pc['textures_decoded']} "
                  f"summary={sum_cold}")
            assert pc["frames"] >= 20, pc
            assert pc["mips_built"] == 0, pc
            assert pc["gpu_waits"] == 0, pc
            assert pc["prefab_binds_async"] >= 1 and pc["prefab_upload_frames"] >= 1, pc
            assert pc["rebound_assets"] == 0, pc
            assert abs(pc["frame_budget_ms"] - (1000.0 / 60.0)) < 2.0, pc
            assert sum_cold.get("inst_valid") == "1" and sum_cold.get("spawn_ready") == "0" and sum_cold.get("became_ready") == "1", sum_cold
            assert int(sum_cold.get("not_ready_frames", "0")) >= 1, sum_cold

            # 2. Warm wall-clock run (same HOME cache).
            rep_warm, sum_warm, _, _ = run_player(
                player_exe, home_dir, "prefab-in-play",
                os.path.join(tmp, "warm.json"), os.path.join(tmp, "warm.txt"), wall=True)
            pw = rep_warm["play"]
            print(f"built warm wall: frames={pw['frames']} longest_ms={pw['longest_frame_ms']:.2f} "
                  f"budget_ms={pw['frame_budget_ms']:.2f} over_budget={pw['frames_over_budget']} "
                  f"mips_built={pw['mips_built']} gpu_waits={pw['gpu_waits']} "
                  f"async_binds={pw['prefab_binds_async']} upload_frames={pw['prefab_upload_frames']} "
                  f"hurry_ms={pw['prefab_hurry_ms']:.2f} summary={sum_warm}")
            assert pw["frames"] >= 20 and pw["mips_built"] == 0 and pw["gpu_waits"] == 0 and pw["prefab_binds_async"] >= 1, pw
            assert pw["rebound_assets"] == 0, pw
            assert sum_warm.get("became_ready") == "1", sum_warm

            # 3. Loading-screen join pattern: loading screen holds while prefab binds.
            rep_scr, sum_scr, _, _ = run_player(
                player_exe, home_dir, "prefab-in-play-screen",
                os.path.join(tmp, "screen.json"), os.path.join(tmp, "screen.txt"), wall=True)
            ps = rep_scr["play"]
            print(f"built loading-screen join: screen_prefab_held_frames={ps.get('screen_prefab_held_frames', -1)} "
                  f"mips_built={ps['mips_built']} gpu_waits={ps['gpu_waits']} summary={sum_scr}")
            # whether the prefab is still pending when the Arena load ends is a race of two background loads: case 3b pins the hold
            assert ps["mips_built"] == 0 and ps["gpu_waits"] == 0, ps
            assert sum_scr.get("became_ready") == "1", sum_scr

            # 3b. A prefab that never commits: the loading screen goes at the wall-time cap, with one Warning naming it (and the ids its
            # held rows name, which the fault switch holds as well).
            rep_held, sum_held, _, out_held = run_player(
                player_exe, home_dir, "prefab-in-play-screen",
                os.path.join(tmp, "held.json"), os.path.join(tmp, "held.txt"), wall=True,
                extra_env=dict(HELD, JAGE_PLAYER_HOLD_PREFABS="1"))
            ph = rep_held["play"]
            warned = re.findall(r"the loading screen goes with (\d+) prefabs(?: and \d+ assets)? pending after (\d+) ms held for them: (\S+)", out_held)
            print(f"built loading-screen join, prefab held: screen_prefab_held_frames={ph.get('screen_prefab_held_frames', -1)} "
                  f"warnings={warned} summary={sum_held}")
            for line in out_held.splitlines():
                if "prefabs pending after" in line:
                    print("held join line:", line)
            assert ph.get("screen_prefab_held_frames", 0) >= 1, ph
            assert len(warned) == 1 and int(warned[0][0]) >= 1 and warned[0][1] == "500" and "JoinShip" in warned[0][2], (warned, out_held[-3000:])
            assert sum_held.get("became_ready") == "0", sum_held

            # 3c. A prefab the game spawns in its first update, behind the splash, that never commits: the start's release
            # (release_with_ui) holds for it to the wall-time cap and goes with one Warning naming it.
            rep_start, sum_start, _, out_start = run_player(
                player_exe, home_dir, "prefab-in-play",
                os.path.join(tmp, "start.json"), os.path.join(tmp, "start.txt"), wall=True,
                extra_env=dict(HELD, JAGE_PLAYER_HOLD_PREFABS="1", JAGE_TESTGAME_PREFAB_AT_START="1"))
            hs = rep_start["hidden"]
            warned_start = re.findall(r"the splash releases with (\d+) prefabs(?: and \d+ assets)? pending after (\d+) ms held for them: (\S+)", out_start)
            print(f"built start's release, prefab held: prefabs_pending_at_release={hs.get('prefabs_pending_at_release', -1)} "
                  f"prefab_held_frames={hs.get('prefab_held_frames', -1)} warnings={warned_start} summary={sum_start}")
            assert hs.get("prefabs_pending_at_release", 0) >= 1 and hs.get("prefab_held_frames", 0) >= 1, hs
            assert len(warned_start) == 1 and warned_start[0][1] == "500" and "JoinShip" in warned_start[0][2], (warned_start, out_start[-3000:])

            # 4. Fixed-hz sync mode: IsVisualReady is immediately true and 0 mips built.
            rep_fix, sum_fix, _, _ = run_player(
                player_exe, home_dir, "prefab-in-play",
                os.path.join(tmp, "fixed.json"), os.path.join(tmp, "fixed.txt"), wall=False)
            pf = rep_fix["play"]
            print(f"built fixed-hz sync: frames={pf['frames']} mips_built={pf['mips_built']} gpu_waits={pf['gpu_waits']} summary={sum_fix}")
            assert pf["mips_built"] == 0 and pf["gpu_waits"] == 0, pf
            assert sum_fix.get("spawn_ready") == "1" and sum_fix.get("became_ready") == "1", sum_fix

            # 5. Assets code names: a system assigns 7 meshes, 3 raw material ids (on 6) and 1 material through Material.FromAsset to new
            # entities on a frame of play. All of them bind off the frame while the entities wait.
            # each mesh with the material the prefab gives it, so the built client's shader pack holds every variant they draw
            meshes = ids["meshes"]
            raw_materials = [mat_hull_oak, mat_hull_oak, mat_rig, mat_rig, mat_prop, mat_prop]
            asset_materials = [mat_banner]
            mesh_env = {"JAGE_TESTGAME_MESH_IDS": ",".join(meshes), "JAGE_TESTGAME_RAW_MATERIAL_IDS": ",".join(raw_materials),
                        "JAGE_TESTGAME_ASSET_MATERIAL_IDS": ",".join(asset_materials)}
            awaited_ids = len(set(meshes)) + len(set(raw_materials)) + len(set(asset_materials))
            rep_mesh, sum_mesh, _, out_mesh = run_player(
                player_exe, home_dir, "mesh-in-play",
                os.path.join(tmp, "mesh.json"), os.path.join(tmp, "mesh.txt"), wall=True, extra_env=mesh_env)
            pm = rep_mesh["play"]
            print(f"built mesh-in-play wall: rebound_assets={pm['rebound_assets']} awaited_assets={pm['awaited_assets']} "
                  f"awaited_frames_peak={pm['awaited_frames_peak']} gpu_waits={pm['gpu_waits']} mips_built={pm['mips_built']} "
                  f"longest_ms={pm['longest_frame_ms']:.2f} over_budget={pm['frames_over_budget']} summary={sum_mesh}")
            for line in out_mesh.splitlines():
                if "was bound on a frame of play" in line:
                    print("mesh-in-play line:", line)
            assert pm["rebound_assets"] == 0, pm
            assert pm["awaited_assets"] == awaited_ids, (pm, awaited_ids)
            assert pm["gpu_waits"] == 0, pm
            assert sum_mesh.get("spawn_ready") == "0" and sum_mesh.get("became_ready") == "1", sum_mesh

            # 5b. The same entities made by the game's first update behind the splash, with the fault switch holding what the renderer
            # awaits: the start's release holds for the assets to the cap and goes with one Warning naming them, in every run
            # (JAGE_ASYNC_PREFAB_START_RUNS repeats it).
            for start_run in range(int(os.environ.get("JAGE_ASYNC_PREFAB_START_RUNS", "1"))):
                rep_mstart, sum_mstart, _, out_mstart = run_player(
                    player_exe, home_dir, "mesh-in-play",
                    os.path.join(tmp, f"mesh-start-{start_run}.json"), os.path.join(tmp, f"mesh-start-{start_run}.txt"), wall=True,
                    extra_env=dict(mesh_env, **HELD, JAGE_PLAYER_HOLD_PREFABS="1", JAGE_TESTGAME_PREFAB_AT_START="1"))
                hs_m = rep_mstart["hidden"]
                warned_start_assets = re.findall(r"the splash releases with (\d+) prefabs and (\d+) assets pending after (\d+) ms held for them: (\S+)", out_mstart)
                print(f"built start's release, assets held (run {start_run + 1}): prefabs_pending_at_release={hs_m.get('prefabs_pending_at_release', -1)} "
                      f"prefab_held_frames={hs_m.get('prefab_held_frames', -1)} warnings={warned_start_assets} summary={sum_mstart}")
                assert hs_m.get("prefabs_pending_at_release", 0) == awaited_ids and hs_m.get("prefab_held_frames", 0) >= 1, (hs_m, out_mstart[-3000:])
                assert len(warned_start_assets) == 1 and warned_start_assets[0][0] == "0" and int(warned_start_assets[0][1]) == awaited_ids and warned_start_assets[0][2] == "500", (warned_start_assets, out_mstart[-3000:])
                assert sum_mstart.get("became_ready") == "0", sum_mstart

            # 5c. The same assignments behind a loading screen in play, with the fault switch holding what the renderer awaits: the
            # loading screen waits for the assets to the cap and goes with one Warning naming them.
            rep_mhold, sum_mhold, _, out_mhold = run_player(
                player_exe, home_dir, "mesh-in-play-screen",
                os.path.join(tmp, "mesh-held.json"), os.path.join(tmp, "mesh-held.txt"), wall=True,
                extra_env=dict(mesh_env, **HELD, JAGE_PLAYER_HOLD_PREFABS="1"))
            hm = rep_mhold["play"]
            warned_assets = re.findall(r"the loading screen goes with (\d+) prefabs and (\d+) assets pending after (\d+) ms held for them: (\S+)", out_mhold)
            print(f"built loading screen, assets held: screen_prefab_held_frames={hm.get('screen_prefab_held_frames', -1)} warnings={warned_assets} summary={sum_mhold}")
            assert hm.get("screen_prefab_held_frames", 0) >= 1, (hm, out_mhold[-3000:])
            assert len(warned_assets) == 1 and warned_assets[0][0] == "0" and int(warned_assets[0][1]) == awaited_ids and warned_assets[0][2] == "500", (warned_assets, out_mhold[-3000:])
            assert sum_mhold.get("became_ready") == "0", sum_mhold

            # 5d. Fixed clock: nothing is awaited, the entities are ready at once and draw as before.
            rep_mfix, sum_mfix, _, _ = run_player(
                player_exe, home_dir, "mesh-in-play",
                os.path.join(tmp, "mesh-fixed.json"), os.path.join(tmp, "mesh-fixed.txt"), wall=False, extra_env=mesh_env)
            pmf = rep_mfix["play"]
            print(f"built mesh-in-play fixed-hz: awaited_assets={pmf['awaited_assets']} rebound_assets={pmf['rebound_assets']} summary={sum_mfix}")
            assert pmf["awaited_assets"] == 0 and sum_mfix.get("spawn_ready") == "1", (pmf, sum_mfix)

            # 6. Assets.Bind behind a loading screen, then the same assignments once the handle is done: nothing is bound on a frame of
            # play and nothing waits (case 5 is the control).
            rep_ahead, sum_ahead, _, _ = run_player(
                player_exe, home_dir, "mesh-in-play-screen",
                os.path.join(tmp, "ahead.json"), os.path.join(tmp, "ahead.txt"), wall=True, extra_env=dict(mesh_env, JAGE_TESTGAME_BIND_AHEAD="1"))
            pa = rep_ahead["play"]
            print(f"built Assets.Bind behind a loading screen: rebound_assets={pa['rebound_assets']} awaited_assets={pa['awaited_assets']} "
                  f"bound_ahead_bytes={pa['bound_ahead_bytes']} screen_prefab_held_frames={pa['screen_prefab_held_frames']} gpu_waits={pa['gpu_waits']} "
                  f"mips_built={pa['mips_built']} summary={sum_ahead}")
            assert pa["rebound_assets"] == 0 and pa["awaited_assets"] == 0, pa
            assert pa["bound_ahead_bytes"] > 0 and pa["gpu_waits"] == 0, pa
            assert sum_ahead.get("spawn_ready") == "1" and sum_ahead.get("became_ready") == "1", sum_ahead

            # Bind the same ids behind the project screen without requesting a scene.
            direct, bound, _, log = run_player(
                player_exe, home_dir, "mesh-in-play-screen",
                os.path.join(tmp, "direct.json"), os.path.join(tmp, "direct.txt"), wall=True,
                extra_env=dict(mesh_env, JAGE_TESTGAME_BIND_AHEAD="1", JAGE_TESTGAME_DIRECT_SCREEN="1"))
            assert "bound under screen True failed 0" in log and "without Application.HideLoadingScreen" not in log, log[-3000:]
            assert direct["play"]["bound_ahead_bytes"] > 0 and bound.get("spawn_ready") == "1", (direct["play"], bound)

            # 6b. The same with the fault switch holding what is bound ahead: the loading screen waits for the handle to the cap and goes
            # with one Warning naming the assets.
            rep_ahold, sum_ahold, _, out_ahold = run_player(
                player_exe, home_dir, "mesh-in-play-screen",
                os.path.join(tmp, "ahead-held.json"), os.path.join(tmp, "ahead-held.txt"), wall=True,
                extra_env=dict(mesh_env, **HELD, JAGE_TESTGAME_BIND_AHEAD="1", JAGE_PLAYER_HOLD_PREFABS="1"))
            pah = rep_ahold["play"]
            warned_ahead = re.findall(r"the loading screen goes with (\d+) prefabs and (\d+) assets pending after (\d+) ms held for them: (\S+)", out_ahold)
            print(f"built Assets.Bind held: screen_prefab_held_frames={pah['screen_prefab_held_frames']} warnings={warned_ahead} summary={sum_ahold}")
            assert pah["screen_prefab_held_frames"] >= 1, pah
            assert len(warned_ahead) == 1 and warned_ahead[0][0] == "0" and int(warned_ahead[0][1]) >= awaited_ids and warned_ahead[0][2] == "500", (warned_ahead, out_ahold[-3000:])
        finally:
            chmod_tree(out_cold, writable=True)


def main():
    global DEADLINE_S, DEADLINE
    if len(sys.argv) == 7 and sys.argv[1] == "--build":
        # ctest TIMEOUT 1800 s: the cold build took 597 s and the warm one 204 s in a loaded push gate
        DEADLINE_S = 1740.0
        DEADLINE = time.monotonic() + DEADLINE_S
        build_client(*sys.argv[2:7])
    elif len(sys.argv) == 4:
        # ctest TIMEOUT 900 s
        DEADLINE_S = 840.0
        DEADLINE = time.monotonic() + DEADLINE_S
        run_client(*sys.argv[1:4])
    else:
        sys.exit("usage: async_prefab.py --build <jage> <project> <assembly> <graph> <client dir> | async_prefab.py <jage> <assembly> <client dir>")


if __name__ == "__main__":
    main()
