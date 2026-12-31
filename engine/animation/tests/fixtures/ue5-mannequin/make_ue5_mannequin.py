# Generates the UE5 Mannequin skeleton fixtures of animation.acceptance (manual 32, "Avatars and retargeting").
# The skeleton follows the UE5 Mannequin hierarchy and bone names (the engine's rig standard), with
# corrective helper bones beside the limbs as Epic's rig carries them; the bone positions and the body are made here,
# no Epic content. Each pose (T and A) is written twice: as glTF through the JAGE Bridge's export profile and as FBX
# with Blender's default FBX settings. The files are byte-reproducible: the script restarts Blender with
# PYTHONHASHSEED=0 (Blender's FBX object ids come from Python's string hash) and writes a fixed FBX time stamp.
# Run from the repository root:
#   Blender --background --factory-startup --python-exit-code 1 --python engine/animation/tests/fixtures/ue5-mannequin/make_ue5_mannequin.py
import datetime
import math
import os
import subprocess
import sys

import bmesh
import bpy
from mathutils import Matrix, Vector

if os.environ.get("PYTHONHASHSEED") != "0":
    env = dict(os.environ, PYTHONHASHSEED="0")
    args = [bpy.app.binary_path, "--background", "--factory-startup", "--python-use-system-env", "--python-exit-code", "1", "--python", os.path.abspath(__file__)]
    sys.exit(subprocess.run(args, env=env).returncode)

from io_scene_fbx import export_fbx_bin  # noqa: E402

FIXED_TIME = datetime.datetime(2026, 12, 11)
_header = export_fbx_bin.fbx_header_elements
export_fbx_bin.fbx_header_elements = lambda root, scene_data, time=None: _header(root, scene_data, FIXED_TIME)

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "tools", "blender"))
import jage_bridge  # noqa: E402

# Blender space: z up, the character faces -y, its left is +x. Metres. (name, parent, head, tail) in the T-pose.
CENTRE = [
    ("root", None, (0, 0, 0), (0, -0.15, 0)),
    ("pelvis", "root", (0, 0, 0.95), (0, 0, 1.0)),
    ("spine_01", "pelvis", (0, 0, 1.0), (0, 0, 1.07)),
    ("spine_02", "spine_01", (0, 0, 1.07), (0, 0, 1.15)),
    ("spine_03", "spine_02", (0, 0, 1.15), (0, 0, 1.24)),
    ("spine_04", "spine_03", (0, 0, 1.24), (0, 0, 1.34)),
    ("spine_05", "spine_04", (0, 0, 1.34), (0, 0, 1.46)),
    ("neck_01", "spine_05", (0, 0, 1.48), (0, 0, 1.53)),
    ("neck_02", "neck_01", (0, 0, 1.53), (0, 0, 1.58)),
    ("head", "neck_02", (0, 0, 1.58), (0, 0, 1.78)),
    ("jaw", "head", (0, -0.02, 1.61), (0, -0.10, 1.58)),
    ("ik_foot_root", "root", (0, 0, 0), (0, 0, 0.1)),
    ("ik_hand_root", "root", (0, 0, 0), (0, 0, 0.1)),
]


def side_bones(s):
    x = 1.0 if s == "l" else -1.0

    def p(px, py, pz):
        return (x * px, py, pz)

    out = [
        ("eye_%s" % s, "head", p(0.032, -0.08, 1.66), p(0.032, -0.10, 1.66)),
        ("clavicle_%s" % s, "spine_05", p(0.03, 0, 1.43), p(0.17, 0, 1.44)),
        ("upperarm_%s" % s, "clavicle_%s" % s, p(0.17, 0, 1.44), p(0.45, 0, 1.44)),
        ("upperarm_twist_01_%s" % s, "upperarm_%s" % s, p(0.17, 0, 1.44), p(0.21, 0, 1.44)),
        ("upperarm_twist_02_%s" % s, "upperarm_%s" % s, p(0.3567, 0, 1.44), p(0.40, 0, 1.44)),
        ("lowerarm_%s" % s, "upperarm_%s" % s, p(0.45, 0, 1.44), p(0.70, 0, 1.44)),
        ("lowerarm_twist_01_%s" % s, "lowerarm_%s" % s, p(0.6167, 0, 1.44), p(0.66, 0, 1.44)),
        ("lowerarm_twist_02_%s" % s, "lowerarm_%s" % s, p(0.5333, 0, 1.44), p(0.57, 0, 1.44)),
        ("hand_%s" % s, "lowerarm_%s" % s, p(0.70, 0, 1.44), p(0.77, 0, 1.44)),
        ("thumb_01_%s" % s, "hand_%s" % s, p(0.72, -0.03, 1.43), p(0.76, -0.06, 1.43)),
        ("thumb_02_%s" % s, "thumb_01_%s" % s, p(0.76, -0.06, 1.43), p(0.79, -0.08, 1.43)),
        ("thumb_03_%s" % s, "thumb_02_%s" % s, p(0.79, -0.08, 1.43), p(0.81, -0.09, 1.43)),
    ]
    for finger, y, length in (("index", -0.022, 1.0), ("middle", -0.006, 1.08), ("ring", 0.010, 1.0), ("pinky", 0.025, 0.8)):
        start = 0.715
        knuckle = start + 0.08
        out.append(("%s_metacarpal_%s" % (finger, s), "hand_%s" % s, p(start, y * 0.6, 1.44), p(knuckle, y, 1.44)))
        parent = "%s_metacarpal_%s" % (finger, s)
        at = knuckle
        for i, seg in enumerate((0.045, 0.03, 0.025)):
            name = "%s_%02d_%s" % (finger, i + 1, s)
            out.append((name, parent, p(at, y, 1.44), p(at + seg * length, y, 1.44)))
            parent = name
            at += seg * length
    out += [
        ("thigh_%s" % s, "pelvis", p(0.09, 0, 0.93), p(0.09, 0, 0.50)),
        ("thigh_twist_01_%s" % s, "thigh_%s" % s, p(0.09, 0, 0.93), p(0.09, 0, 0.89)),
        ("thigh_twist_02_%s" % s, "thigh_%s" % s, p(0.09, 0, 0.6433), p(0.09, 0, 0.60)),
        ("calf_%s" % s, "thigh_%s" % s, p(0.09, 0, 0.50), p(0.09, 0, 0.08)),
        ("calf_twist_01_%s" % s, "calf_%s" % s, p(0.09, 0, 0.22), p(0.09, 0, 0.18)),
        ("calf_twist_02_%s" % s, "calf_%s" % s, p(0.09, 0, 0.36), p(0.09, 0, 0.32)),
        ("foot_%s" % s, "calf_%s" % s, p(0.09, 0, 0.08), p(0.09, -0.13, 0.01)),
        ("ball_%s" % s, "foot_%s" % s, p(0.09, -0.13, 0.01), p(0.09, -0.20, 0.01)),
        ("ik_foot_%s" % s, "ik_foot_root", p(0.09, 0, 0.08), p(0.09, -0.1, 0.08)),
    ]
    # corrective helpers: a root at the joint with leaves around it, and leaves beside a segment
    helpers = [
        ("clavicle_out_%s", "clavicle_%s", (0.15, 0, 1.47)), ("clavicle_scap_%s", "clavicle_%s", (0.10, 0.06, 1.42)),
        ("spine_04_latissimus_%s", "spine_04", (0.12, 0.04, 1.28)),
        ("upperarm_correctiveRoot_%s", "upperarm_%s", (0.17, 0, 1.44)),
        ("upperarm_bck_%s", "upperarm_correctiveRoot_%s", (0.19, 0.05, 1.44)), ("upperarm_fwd_%s", "upperarm_correctiveRoot_%s", (0.19, -0.05, 1.44)),
        ("upperarm_in_%s", "upperarm_correctiveRoot_%s", (0.19, 0, 1.39)), ("upperarm_out_%s", "upperarm_correctiveRoot_%s", (0.19, 0, 1.49)),
        ("lowerarm_correctiveRoot_%s", "lowerarm_%s", (0.45, 0, 1.44)),
        ("lowerarm_bck_%s", "lowerarm_correctiveRoot_%s", (0.46, 0.04, 1.44)), ("lowerarm_fwd_%s", "lowerarm_correctiveRoot_%s", (0.46, -0.04, 1.44)),
        ("lowerarm_in_%s", "lowerarm_correctiveRoot_%s", (0.46, 0, 1.40)), ("lowerarm_out_%s", "lowerarm_correctiveRoot_%s", (0.46, 0, 1.48)),
        ("wrist_inner_%s", "lowerarm_%s", (0.68, 0, 1.41)), ("wrist_outer_%s", "lowerarm_%s", (0.68, 0, 1.47)),
        ("thigh_correctiveRoot_%s", "thigh_%s", (0.09, 0, 0.93)),
        ("thigh_bck_%s", "thigh_correctiveRoot_%s", (0.09, 0.07, 0.90)), ("thigh_fwd_%s", "thigh_correctiveRoot_%s", (0.09, -0.07, 0.90)),
        ("thigh_in_%s", "thigh_correctiveRoot_%s", (0.03, 0, 0.90)), ("thigh_out_%s", "thigh_correctiveRoot_%s", (0.15, 0, 0.90)),
        ("calf_correctiveRoot_%s", "calf_%s", (0.09, 0, 0.50)),
        ("calf_knee_%s", "calf_correctiveRoot_%s", (0.09, -0.06, 0.50)), ("calf_kneeBack_%s", "calf_correctiveRoot_%s", (0.09, 0.06, 0.50)),
        ("ankle_bck_%s", "calf_%s", (0.09, 0.05, 0.10)), ("ankle_fwd_%s", "calf_%s", (0.09, -0.05, 0.10)),
    ]
    for name, parent, head in helpers:
        h = p(*head)
        out.append((name % s, parent if "%" not in parent else parent % s, h, (h[0], h[1], h[2] + 0.02)))
    return out


IK_HANDS = [("ik_hand_gun", "ik_hand_root", "hand_r"), ("ik_hand_l", "ik_hand_gun", "hand_l"), ("ik_hand_r", "ik_hand_gun", "hand_r")]
ARM_ROOTS = {"upperarm_l": 1.0, "upperarm_r": -1.0}


def skeleton(arm_down_degrees):
    bones = list(CENTRE) + side_bones("l") + side_bones("r")
    parent = {n: p for n, p, _, _ in bones}

    def arm_of(name):
        while name is not None:
            if name in ARM_ROOTS:
                return name
            name = parent.get(name)
        return None

    placed = {}
    for name, par, head, tail in bones:
        head, tail = Vector(head), Vector(tail)
        root = arm_of(name)
        if root is not None and arm_down_degrees != 0:
            pivot = Vector(next(h for n, _, h, _ in bones if n == root))
            turn = Matrix.Rotation(math.radians(arm_down_degrees) * ARM_ROOTS[root], 3, "Y")
            head, tail = pivot + turn @ (head - pivot), pivot + turn @ (tail - pivot)
        placed[name] = (par, head, tail)
    for name, par, hand in IK_HANDS:
        h = placed[hand][1]
        placed[name] = (par, h.copy(), h + Vector((0, -0.1, 0)))
    order = [n for n, _, _, _ in bones]
    order[order.index("ik_hand_root") + 1:order.index("ik_hand_root") + 1] = [n for n, _, _ in IK_HANDS]
    return [(n, placed[n][0], placed[n][1], placed[n][2]) for n in order]


def reset():
    bpy.ops.wm.read_factory_settings(use_empty=True)


def build_armature(bones):
    data = bpy.data.armatures.new("UE5Mannequin")
    rig = bpy.data.objects.new("Armature", data)
    bpy.context.scene.collection.objects.link(rig)
    bpy.context.view_layer.objects.active = rig
    bpy.ops.object.mode_set(mode="EDIT")
    for name, par, head, tail in bones:
        eb = data.edit_bones.new(name)
        eb.head, eb.tail, eb.roll = head, tail, 0.0
        eb.use_deform = not name.startswith("ik_") and name != "root"
        if par is not None:
            eb.parent = data.edit_bones[par]
    bpy.ops.object.mode_set(mode="OBJECT")
    return rig


def tube(bm, groups, a, b, radius, rings):
    # a tube from a to b, its rings weighted rigidly to the bone that covers that stretch: rings = [(fraction, bone)]
    axis = (b - a)
    up = Vector((0, 0, 1)) if abs(axis.normalized().z) < 0.9 else Vector((1, 0, 0))
    u = axis.cross(up).normalized()
    v = axis.cross(u).normalized()
    deform = bm.verts.layers.deform.verify()
    sides = 6
    previous = None
    steps = 6 if len(rings) > 1 else 1
    for k in range(steps + 1):
        f = k / steps
        bone = rings[0][1]
        for start, name in rings:
            if f >= start - 1e-6:
                bone = name
        centre = a + axis * f
        ring = []
        for i in range(sides):
            t = 2 * math.pi * i / sides
            vert = bm.verts.new(centre + (u * math.cos(t) + v * math.sin(t)) * radius)
            vert[deform][groups[bone]] = 1.0
            ring.append(vert)
        if previous is not None:
            for i in range(sides):
                bm.faces.new((previous[i], previous[(i + 1) % sides], ring[(i + 1) % sides], ring[i])).smooth = True
        previous = ring


def build_body(rig, bones):
    pos = {n: (h, t) for n, _, h, t in bones}
    names = [n for n, _, _, _ in bones if not n.startswith("ik_") and n != "root"]
    mesh = bpy.data.meshes.new("body")
    body = bpy.data.objects.new("body", mesh)
    bpy.context.scene.collection.objects.link(body)
    groups = {}
    for n in names:
        groups[n] = body.vertex_groups.new(name=n).index
    bm = bmesh.new()

    def seg(name, child, radius, twists=()):
        a = pos[name][0]
        b = pos[child][0] if child else pos[name][1]
        rings = [(0.0, name)]
        length = (b - a).length
        for t in twists:
            rings.append((((pos[t][0] - a).dot((b - a).normalized())) / length, t))
        rings.sort()
        tube(bm, groups, a, b, radius, rings)

    for n, r in (("pelvis", 0.15), ("spine_01", 0.14), ("spine_02", 0.14), ("spine_03", 0.15), ("spine_04", 0.16), ("spine_05", 0.16)):
        seg(n, None, r)
    seg("neck_01", "neck_02", 0.05)
    seg("neck_02", "head", 0.05)
    seg("head", None, 0.10)
    seg("jaw", None, 0.03)
    for s in ("l", "r"):
        seg("eye_%s" % s, None, 0.012)
        seg("clavicle_%s" % s, "upperarm_%s" % s, 0.05)
        seg("upperarm_%s" % s, "lowerarm_%s" % s, 0.05, ("upperarm_twist_01_%s" % s, "upperarm_twist_02_%s" % s))
        seg("lowerarm_%s" % s, "hand_%s" % s, 0.04, ("lowerarm_twist_02_%s" % s, "lowerarm_twist_01_%s" % s))
        seg("hand_%s" % s, None, 0.035)
        for f in ("thumb", "index", "middle", "ring", "pinky"):
            for i in (1, 2, 3):
                seg("%s_%02d_%s" % (f, i, s), None, 0.009)
            if f != "thumb":
                seg("%s_metacarpal_%s" % (f, s), None, 0.01)
        seg("thigh_%s" % s, "calf_%s" % s, 0.08, ("thigh_twist_01_%s" % s, "thigh_twist_02_%s" % s))
        seg("calf_%s" % s, "foot_%s" % s, 0.06, ("calf_twist_02_%s" % s, "calf_twist_01_%s" % s))
        seg("foot_%s" % s, "ball_%s" % s, 0.045)
        seg("ball_%s" % s, None, 0.035)
    bm.to_mesh(mesh)
    bm.free()
    mesh.uv_layers.new(name="UVMap")
    material = bpy.data.materials.new("skin")
    mesh.materials.append(material)
    body.parent = rig
    modifier = body.modifiers.new("Armature", "ARMATURE")
    modifier.object = rig
    return body


def export(pose_name, arm_down):
    reset()
    bones = skeleton(arm_down)
    rig = build_armature(bones)
    body = build_body(rig, bones)
    bpy.ops.object.select_all(action="DESELECT")
    rig.select_set(True)
    body.select_set(True)
    bpy.context.view_layer.objects.active = rig
    base = os.path.join(HERE, "ue5-mannequin-%s" % pose_name)
    bpy.ops.export_scene.gltf(filepath=base + ".gltf", use_selection=True, **jage_bridge.EXPORT_PROFILE)
    bpy.ops.export_scene.fbx(filepath=base + ".fbx", use_selection=True)


export("tpose", 0)
export("apose", 45)
print("ue5-mannequin fixtures written")
