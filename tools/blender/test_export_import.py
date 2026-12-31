# Headless check of the model export: `jage model-export` writes the greybox as .glb and .fbx, Blender imports each,
# and its object, vertex, face and material counts, the cube's size and the world places must match.
# Run: blender -b --factory-startup --python-exit-code 1 --python tools/blender/test_export_import.py -- <jage executable> <work dir>
import os
import subprocess
import sys

import bpy

jage, work = sys.argv[sys.argv.index("--") + 1:][:2]
source = os.path.join(work, "greybox_source.glb")
assert os.path.isfile(source), "the greybox source %s is missing" % source


def expect(condition, message):
    if not condition:
        raise AssertionError(message)


def near(a, b, eps=1e-4):
    return all(abs(x - y) <= eps for x, y in zip(a, b))


# JAGE is Y up, metres, right-handed; Blender is Z up: (x, y, z) becomes (x, -z, y).
# Root at (2, 1, -3), the cube 0.5 m above it, the empty pivot 2 m above it.
CUBE_CENTER = (2.0, 3.0, 1.5)
PIVOT_PLACE = (2.0, 3.0, 3.0)
VERTICES = {"glb": 24, "fbx": 8}  # glTF keeps one vertex per corner and normal; FBX shares the 8 control points


def check(kind):
    out = os.path.join(work, "greybox." + kind)
    if os.path.exists(out):
        os.remove(out)
    run = subprocess.run([jage, "model-export", source, "--out", out], capture_output=True, text=True)
    expect(run.returncode == 0 and os.path.getsize(out) > 0, "jage model-export %s failed: %s%s" % (kind, run.stdout, run.stderr))
    bpy.ops.wm.read_factory_settings(use_empty=True)
    if kind == "glb":
        bpy.ops.import_scene.gltf(filepath=out)
    else:
        bpy.ops.import_scene.fbx(filepath=out)
    objects = list(bpy.context.scene.objects)
    meshes = [o for o in objects if o.type == "MESH"]
    empties = [o for o in objects if o.type == "EMPTY"]
    expect(len(meshes) == 1, "%s: %d mesh objects, expected 1" % (kind, len(meshes)))
    cube = meshes[0]
    data = cube.data
    materials = sorted(s.material.name for s in cube.material_slots if s.material)
    corners = [cube.matrix_world @ v.co for v in data.vertices]
    lo = [min(c[i] for c in corners) for i in range(3)]
    hi = [max(c[i] for c in corners) for i in range(3)]
    dims = tuple(hi[i] - lo[i] for i in range(3))
    center = tuple((hi[i] + lo[i]) / 2 for i in range(3))
    pivot = next((o for o in empties if o.name.startswith("Pivot")), None)
    print("export-check %s: objects=%d meshes=%d empties=%d vertices=%d faces=%d materials=%s dims=(%.4f, %.4f, %.4f) center=(%.4f, %.4f, %.4f)"
          % (kind, len(objects), len(meshes), len(empties), len(data.vertices), len(data.polygons), materials, dims[0], dims[1], dims[2], center[0], center[1], center[2]))
    expect(len(objects) == 3 and len(empties) == 2, "%s: %d objects with %d empties, expected 3 with 2" % (kind, len(objects), len(empties)))
    expect(len(data.vertices) == VERTICES[kind], "%s: %d vertices, expected %d" % (kind, len(data.vertices), VERTICES[kind]))
    expect(len(data.polygons) == 12, "%s: %d faces, expected 12 triangles" % (kind, len(data.polygons)))
    expect(materials == ["Concrete", "Marker"], "%s: materials %s" % (kind, materials))
    expect(near(dims, (1.0, 1.0, 1.0)), "%s: the 1 m cube is %s in Blender" % (kind, dims))
    expect(near(center, CUBE_CENTER), "%s: the cube sits at %s, expected %s" % (kind, center, CUBE_CENTER))
    expect(pivot is not None and near(tuple(pivot.matrix_world.translation), PIVOT_PLACE), "%s: the pivot is not at %s" % (kind, PIVOT_PLACE))
    expect(cube.parent is not None and cube.parent.name.startswith("Greybox") and pivot.parent is cube.parent, "%s: the hierarchy is not Greybox > Cube, Pivot" % kind)


def world_corners(kind, name):
    source = os.path.join(work, name)
    out = os.path.join(work, "transformed." + kind)
    run = subprocess.run([jage, "model-export", source, "--out", out], capture_output=True, text=True)
    expect(run.returncode == 0, "jage model-export %s failed: %s%s" % (kind, run.stdout, run.stderr))
    bpy.ops.wm.read_factory_settings(use_empty=True)
    if kind == "glb":
        bpy.ops.import_scene.gltf(filepath=out)
    else:
        bpy.ops.import_scene.fbx(filepath=out)
    cube = next(o for o in bpy.context.scene.objects if o.type == "MESH")
    return [tuple(cube.matrix_world @ v.co) for v in cube.data.vertices]


for kind in ("glb", "fbx"):
    check(kind)
# a rotated, non-uniformly scaled child under a rotated root: both importers must place every corner alike
glb_corners = world_corners("glb", "transformed_source.glb")
fbx_corners = world_corners("fbx", "transformed_source.glb")
print("export-check transformed: glb vertices=%d fbx vertices=%d" % (len(glb_corners), len(fbx_corners)))
expect(all(any(near(a, b, 2e-3) for b in fbx_corners) for a in glb_corners), "a glTF corner has no FBX twin: glb %s fbx %s" % (glb_corners, fbx_corners))
expect(all(any(near(a, b, 2e-3) for b in glb_corners) for a in fbx_corners), "an FBX corner has no glTF twin: glb %s fbx %s" % (glb_corners, fbx_corners))
print("export-import-ok")
