# Headless test of the JAGE Blender bridge: builds a small scene, sends a selection and a
# collection into a temporary project, and checks the files the watcher would import.
# Run: blender -b --factory-startup --python tools/blender/test_bridge.py -- <tmp project dir> <jage>
import errno
import os
import shutil
import sys
import json
import bpy

project = sys.argv[sys.argv.index("--") + 1]
jage = sys.argv[sys.argv.index("--") + 2]
shutil.rmtree(project, ignore_errors=True)
os.makedirs(os.path.join(project, "assets"), exist_ok=True)
sys.dont_write_bytecode = True
with open(os.path.join(project, "project.json"), "w", encoding="utf-8") as f:
    json.dump({"format": "jage-project", "version": 1, "name": "bridge"}, f)
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__))))
import jage_bridge  # noqa: E402

jage_bridge.register()
bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.jage.project_root = project
scene.jage.subfolder = "props"
scene.jage.size_class = "prop"
scene["note"] = "the user's own"

bpy.ops.mesh.primitive_cube_add(size=1.0)
crate = bpy.context.object
crate.name = "Crate"
mat = bpy.data.materials.new("CrateMat")
crate.data.materials.append(mat)
bpy.ops.object.mode_set(mode="EDIT")
bpy.ops.uv.smart_project()
bpy.ops.object.mode_set(mode="OBJECT")

# selection send
bpy.ops.object.select_all(action="DESELECT")
crate.select_set(True)
bpy.context.view_layer.objects.active = crate
result = bpy.ops.jage.send_selection()
assert result == {"FINISHED"}, result
with open(os.path.join(project, "assets", "props", "Crate.gltf"), encoding="utf-8") as f:
    sent = f.read()
assert json.loads(sent)["scenes"][0]["extras"] == {"note": "the user's own"} and os.path.abspath(project) not in sent, "the selection send wrote the add-on's settings: %s" % json.loads(sent)["scenes"]

# a send that fails half way leaves the files of the earlier one
sent_files = {name: open(os.path.join(project, "assets", "props", name), "rb").read() for name in ("Crate.bin", "Crate.gltf")}
crate.data.vertices[0].co.z -= 0.1
real_replace = os.replace


def replace_but_model(source, target):
    if target == os.path.join(project, "assets", "props", "Crate.gltf"):
        raise PermissionError(errno.EACCES, "Permission denied (simulated)", target)
    return real_replace(source, target)


refused = ""
os.replace = replace_but_model
try:
    bpy.ops.jage.send_selection()
except RuntimeError as e:
    refused = str(e)
finally:
    os.replace = real_replace
assert "cannot write" in refused and "Crate.gltf" in refused, refused
for name, data in sent_files.items():
    assert open(os.path.join(project, "assets", "props", name), "rb").read() == data, "the failed send changed " + name

# when the way back fails too, the earlier file is kept and named
def replace_once(source, target):
    if target == os.path.join(project, "assets", "props", "Crate.gltf") or os.path.basename(os.path.dirname(source)) == "replaced":
        raise PermissionError(errno.EACCES, "Permission denied (simulated)", target)
    return real_replace(source, target)


os.replace = replace_once
try:
    bpy.ops.jage.send_selection()
except RuntimeError as e:
    refused = str(e)
finally:
    os.replace = real_replace
kept = [os.path.join(folder, "Crate.bin") for folder, _, names in os.walk(os.path.join(project, ".jage", "bridge-staging")) if os.path.basename(folder) == "replaced" and "Crate.bin" in names]
assert len(kept) == 1 and open(kept[0], "rb").read() == sent_files["Crate.bin"], "the earlier Crate.bin is gone: %s" % kept
assert "not put back: Crate.bin" in refused and os.path.dirname(kept[0]) in refused, refused
real_replace(kept[0], os.path.join(project, "assets", "props", "Crate.bin"))

# a scale problem is refused
bpy.ops.mesh.primitive_cube_add(size=1.0)
huge = bpy.context.object
huge.name = "Huge"
huge.scale = (50, 50, 50)
bpy.ops.object.transform_apply(scale=True)
huge.data.materials.append(mat)
bpy.ops.object.mode_set(mode="EDIT"); bpy.ops.uv.smart_project(); bpy.ops.object.mode_set(mode="OBJECT")
bpy.ops.object.select_all(action="DESELECT")
huge.select_set(True)
bpy.context.view_layer.objects.active = huge
refused = False
try:
    bpy.ops.jage.send_selection()
except RuntimeError as e:  # background mode raises the operator's error report
    refused = "outside the prop range" in str(e)
assert refused, "a 50 m prop passed the size check"
bpy.data.objects.remove(huge)

# collection send: two top-level objects, one child
coll = bpy.data.collections.new("Camp")
scene.collection.children.link(coll)
for name, loc in (("Tent", (2, 0, 0)), ("Fire", (-2, 0, 0))):
    bpy.ops.mesh.primitive_cube_add(size=1.0, location=loc)
    ob = bpy.context.object
    ob.name = name
    ob.data.materials.append(mat)
    bpy.ops.object.mode_set(mode="EDIT"); bpy.ops.uv.smart_project(); bpy.ops.object.mode_set(mode="OBJECT")
    for c in ob.users_collection:
        c.objects.unlink(ob)
    coll.objects.link(ob)
bpy.ops.mesh.primitive_cube_add(size=0.5, location=(2, 0, 1))
pole = bpy.context.object
pole.name = "Pole"
pole.data.materials.append(mat)
bpy.ops.object.mode_set(mode="EDIT"); bpy.ops.uv.smart_project(); bpy.ops.object.mode_set(mode="OBJECT")
for c in pole.users_collection:
    c.objects.unlink(pole)
coll.objects.link(pole)
pole.parent = bpy.data.objects["Tent"]
layer_coll = bpy.context.view_layer.layer_collection.children[coll.name]
bpy.context.view_layer.active_layer_collection = layer_coll
assert bpy.ops.jage.send_collection() == {"FINISHED"}
prefab_path = os.path.join(project, "assets", "props", "Camp.prefab")
assert os.path.isfile(prefab_path), "no prefab document"
with open(prefab_path, encoding="utf-8") as f:
    prefab = json.load(f)
assert prefab["type"] == "prefab" and len(prefab["children"]) == 2, prefab
assert all(os.path.isfile(os.path.join(project, "assets", "props", c["model"])) for c in prefab["children"])
assert prefab["children"][0]["translation"][0] == 2.0 or prefab["children"][1]["translation"][0] == 2.0
# a character's rig: UE5 Mannequin bone names; without hand_l the send is refused with the engine's rig line, with it the rig passes
scene.jage.size_class = "character"
scene.jage.subfolder = "characters"
scene.jage.jage_executable = jage
BONES = [  # name, parent, head, tail (Blender metres, Z up, the character facing -Y)
    ("root", None, (0, 0, 0), (0, 0.1, 0)), ("pelvis", "root", (0, 0, 1.0), (0, 0, 1.1)),
    ("spine_01", "pelvis", (0, 0, 1.1), (0, 0, 1.25)), ("spine_02", "spine_01", (0, 0, 1.25), (0, 0, 1.4)), ("spine_03", "spine_02", (0, 0, 1.4), (0, 0, 1.5)),
    ("neck_01", "spine_03", (0, 0, 1.5), (0, 0, 1.6)), ("head", "neck_01", (0, 0, 1.6), (0, 0, 1.8)),
]
for side, x in (("l", 1), ("r", -1)):
    BONES += [
        ("clavicle_" + side, "spine_03", (0.05 * x, 0, 1.45), (0.18 * x, 0, 1.45)), ("upperarm_" + side, "clavicle_" + side, (0.18 * x, 0, 1.45), (0.48 * x, 0, 1.45)),
        ("lowerarm_" + side, "upperarm_" + side, (0.48 * x, 0, 1.45), (0.75 * x, 0, 1.45)), ("hand_" + side, "lowerarm_" + side, (0.75 * x, 0, 1.45), (0.85 * x, 0, 1.45)),
        ("thigh_" + side, "pelvis", (0.1 * x, 0, 1.0), (0.1 * x, 0, 0.55)), ("calf_" + side, "thigh_" + side, (0.1 * x, 0, 0.55), (0.1 * x, 0, 0.1)),
        ("foot_" + side, "calf_" + side, (0.1 * x, 0, 0.1), (0.1 * x, -0.12, 0.03)), ("ball_" + side, "foot_" + side, (0.1 * x, -0.12, 0.03), (0.1 * x, -0.2, 0.03)),
    ]


def character(name, leave_out):
    bpy.ops.object.select_all(action="DESELECT")
    arm_data = bpy.data.armatures.new(name + "Rig")
    rig = bpy.data.objects.new(name, arm_data)
    scene.collection.objects.link(rig)
    bpy.context.view_layer.objects.active = rig
    bpy.ops.object.mode_set(mode="EDIT")
    for bone, parent, head, tail in BONES:
        if bone == leave_out:
            continue
        eb = arm_data.edit_bones.new(bone)
        eb.head, eb.tail = head, tail
        if parent:
            eb.parent = arm_data.edit_bones[parent]
    bpy.ops.object.mode_set(mode="OBJECT")
    bpy.ops.mesh.primitive_cube_add(size=1.0, location=(0, 0, 0.9))
    body = bpy.context.object
    body.name = name + "Body"
    body.scale = (0.4, 0.3, 1.8)
    bpy.ops.object.transform_apply(scale=True)
    body.data.materials.append(mat)
    bpy.ops.object.mode_set(mode="EDIT"); bpy.ops.uv.smart_project(); bpy.ops.object.mode_set(mode="OBJECT")
    body.vertex_groups.new(name="pelvis").add([v.index for v in body.data.vertices], 1.0, "REPLACE")
    body.modifiers.new("Armature", "ARMATURE").object = rig
    body.parent = rig
    bpy.ops.object.select_all(action="DESELECT")
    rig.select_set(True)
    body.select_set(True)
    bpy.context.view_layer.objects.active = rig
    return rig, body


rig, body = character("Handless", "hand_l")
refused = ""
try:
    bpy.ops.jage.send_selection()
except RuntimeError as e:
    refused = str(e)
assert "Rig: expected a humanoid skeleton such as the UE5 Mannequin; slot LeftHand not found below lowerarm_l" in refused, refused
assert not scene.jage.rig_ok and scene.jage.rig_status.startswith("Rig: expected"), scene.jage.rig_status
assert not os.path.exists(os.path.join(project, "assets", "characters")) or not os.listdir(os.path.join(project, "assets", "characters")), "a refused character reached the assets folder"
for ob in (body, rig):
    bpy.data.objects.remove(ob)
rig, body = character("Mannequin", None)
# a rename works only within one filesystem: one that leaves the project stands for a temp folder on another device
real_replace = os.replace


def replace_within_project(source, target):
    if os.path.commonpath([os.path.realpath(source), os.path.realpath(project)]) != os.path.realpath(project):
        raise OSError(errno.EXDEV, "Invalid cross-device link (simulated)", source)
    return real_replace(source, target)


os.replace = replace_within_project
try:
    assert bpy.ops.jage.send_selection() == {"FINISHED"}
finally:
    os.replace = real_replace
assert scene.jage.rig_ok and scene.jage.rig_status.startswith("Rig: humanoid ok ("), scene.jage.rig_status
assert os.path.isfile(os.path.join(project, "assets", "characters", "Mannequin.gltf")), "the character send wrote no glTF"
print("rig check: " + refused.strip().splitlines()[-1] + " | " + scene.jage.rig_status)
print("bridge-test-ok")
