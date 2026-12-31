# Writes blender_rig_yup.fbx (Blender's default axes: Y up, -Z forward) and blender_rig_zup.fbx (Z up, Y forward) of one
# skinned, animated character, so the FBX import can be checked to give the same model for both (manual 10, "FBX axes"),
# blender_rig_apply_transform.fbx of the same rig with "Apply Transform" (mesh data baked, armature not),
# blender_rig_all_actions.fbx and blender_rig.glb of the same walk as the exporters write it by default (the FBX then holds a
# constant curve on the armature's node), and
# blender_prop_default.fbx and blender_prop_apply_transform.fbx of one static prop exported both ways.
# nice -n 19 /Applications/Blender.app/Contents/MacOS/Blender --background --factory-startup --python blender_axis_rigs.py -- <out dir>
import os
import sys

import bpy
from mathutils import Quaternion

out_dir = sys.argv[sys.argv.index("--") + 1] if "--" in sys.argv else os.path.dirname(os.path.abspath(__file__))

bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.render.fps = 30
scene.frame_start = 1
scene.frame_end = 31

# A character standing on the ground at the origin, 1.8 m tall, facing Blender's front (-Y): a column with a nose in front.
verts, faces = [], []


def box(x0, x1, y0, y1, z0, z1):
    b = len(verts)
    verts.extend([(x0, y0, z0), (x1, y0, z0), (x1, y1, z0), (x0, y1, z0), (x0, y0, z1), (x1, y0, z1), (x1, y1, z1), (x0, y1, z1)])
    faces.extend([(b + 0, b + 3, b + 2, b + 1), (b + 4, b + 5, b + 6, b + 7), (b + 0, b + 1, b + 5, b + 4),
                  (b + 1, b + 2, b + 6, b + 5), (b + 2, b + 3, b + 7, b + 6), (b + 3, b + 0, b + 4, b + 7)])


for z0, z1 in ((0.0, 0.45), (0.45, 0.9), (0.9, 1.1), (1.1, 1.5), (1.5, 1.8)):
    box(-0.2, 0.2, -0.1, 0.1, z0, z1)
box(-0.03, 0.03, -0.25, -0.1, 1.6, 1.66)
mesh = bpy.data.meshes.new("Body")
mesh.from_pydata(verts, [], faces)
mesh.update()
body = bpy.data.objects.new("Body", mesh)
scene.collection.objects.link(body)

arm_data = bpy.data.armatures.new("Armature")
arm = bpy.data.objects.new("Armature", arm_data)
scene.collection.objects.link(arm)
bpy.context.view_layer.objects.active = arm
bpy.ops.object.mode_set(mode="EDIT")
bones = {}
for name, head, tail, parent, roll in (("pelvis", (0, 0, 0.9), (0, 0, 1.1), None, 0.0),
                                       ("spine_01", (0, 0, 1.1), (0, 0, 1.5), "pelvis", 0.3),
                                       ("head", (0, 0, 1.5), (0, 0, 1.8), "spine_01", 0.0),
                                       ("thigh_l", (0.1, 0, 0.9), (0.1, -0.05, 0.45), "pelvis", 0.0),
                                       ("thigh_r", (-0.1, 0, 0.9), (-0.1, -0.05, 0.45), "pelvis", 0.0)):
    b = arm_data.edit_bones.new(name)
    b.head, b.tail, b.roll = head, tail, roll
    if parent:
        b.parent = bones[parent]
        b.use_connect = name in ("spine_01", "head")
    bones[name] = b
bpy.ops.object.mode_set(mode="OBJECT")

body.parent = arm
mod = body.modifiers.new("Armature", "ARMATURE")
mod.object = arm
groups = {n: body.vertex_groups.new(name=n) for n in ("pelvis", "spine_01", "head", "thigh_l", "thigh_r")}
for v in mesh.vertices:
    x, y, z = v.co
    if z >= 1.5:
        groups["head"].add([v.index], 1.0, "REPLACE")
    elif z >= 1.1:
        groups["spine_01"].add([v.index], 0.7, "REPLACE")
        groups["pelvis"].add([v.index], 0.3, "REPLACE")
    elif z >= 0.9:
        groups["pelvis"].add([v.index], 1.0, "REPLACE")
    else:
        groups["thigh_l" if x > 0 else "thigh_r"].add([v.index], 1.0, "REPLACE")

# A take "Walk": the pelvis moves forward and bobs, the spine twists, the head nods, the thighs swing.
arm.animation_data_create()
arm.animation_data.action = bpy.data.actions.new("Walk")
pose = arm.pose.bones
# Frame 1 is the rest pose, so the exported node transforms are the pose the skin was bound in.
for frame, fwd, bob, twist, nod, swing in ((1, 0.0, 0.0, 0.0, 0.0, 0.0), (11, 0.4, 0.05, 0.3, 0.2, 0.4),
                                           (21, 0.8, 0.0, -0.2, -0.1, -0.4), (31, 1.2, 0.05, 0.0, 0.0, 0.0)):
    pose["pelvis"].location = (0.0, bob, fwd)  # bone space: the pelvis points up, its +Z is Blender's -Y
    pose["pelvis"].keyframe_insert("location", frame=frame)
    pose["spine_01"].rotation_quaternion = Quaternion((0, 1, 0), twist)
    pose["spine_01"].keyframe_insert("rotation_quaternion", frame=frame)
    pose["head"].rotation_quaternion = Quaternion((1, 0, 0), nod)
    pose["head"].keyframe_insert("rotation_quaternion", frame=frame)
    pose["thigh_l"].rotation_quaternion = Quaternion((1, 0, 0), swing)
    pose["thigh_l"].keyframe_insert("rotation_quaternion", frame=frame)
    pose["thigh_r"].rotation_quaternion = Quaternion((1, 0, 0), -swing)
    pose["thigh_r"].keyframe_insert("rotation_quaternion", frame=frame)
scene.frame_set(1)

for suffix, forward, up in (("yup", "-Z", "Y"), ("zup", "Y", "Z")):
    bpy.ops.export_scene.fbx(filepath=os.path.join(out_dir, "blender_rig_%s.fbx" % suffix), axis_forward=forward, axis_up=up,
                             object_types={"ARMATURE", "MESH"}, add_leaf_bones=False, bake_anim_use_all_actions=False,
                             bake_anim_use_nla_strips=False)
bpy.ops.export_scene.fbx(filepath=os.path.join(out_dir, "blender_rig_apply_transform.fbx"), bake_space_transform=True,
                         object_types={"ARMATURE", "MESH"}, add_leaf_bones=False, bake_anim_use_all_actions=False,
                         bake_anim_use_nla_strips=False)
bpy.ops.export_scene.fbx(filepath=os.path.join(out_dir, "blender_rig_all_actions.fbx"), object_types={"ARMATURE", "MESH"},
                         add_leaf_bones=False)
bpy.ops.export_scene.gltf(filepath=os.path.join(out_dir, "blender_rig.glb"), export_format="GLB")

# A static prop: a post 1.8 m tall with a nose toward Blender's front (-Y), standing on the ground at (1, 0, 0).
verts.clear()
faces.clear()
box(-0.1, 0.1, -0.1, 0.1, 0.0, 1.8)
box(-0.03, 0.03, -0.25, -0.1, 1.6, 1.66)
prop_mesh = bpy.data.meshes.new("Post")
prop_mesh.from_pydata(verts, [], faces)
prop_mesh.update()
prop = bpy.data.objects.new("Post", prop_mesh)
prop.location = (1.0, 0.0, 0.0)
scene.collection.objects.link(prop)
for ob in scene.objects:
    ob.select_set(ob == prop)
for name, bake in (("blender_prop_default", False), ("blender_prop_apply_transform", True)):
    bpy.ops.export_scene.fbx(filepath=os.path.join(out_dir, name + ".fbx"), bake_space_transform=bake, use_selection=True,
                             object_types={"MESH"})
