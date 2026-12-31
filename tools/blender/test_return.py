# The bridge's return direction headless (manual 10, "Blender bridge"): the editor's blender.open writes the exchange folder of a
# scene entity's model, the add-on opens it, an edit is sent back over the same asset, and the asset keeps its id and its reference.
# blender -b --factory-startup --python test_return.py -- <jage> <project folder> <fixture .glb>
import json
import os
import re
import shutil
import struct
import tempfile
import subprocess
import sys
import types

import bpy

jage, project, fixture = sys.argv[sys.argv.index("--") + 1:][:3]
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import jage_bridge  # noqa: E402


def run(*args):
    p = subprocess.run([jage, *args], capture_output=True, text=True)
    assert p.returncode == 0, "%s failed: %s %s" % (" ".join(args), p.stdout, p.stderr)
    return p.stdout


def edit(command, *pairs):
    out = run("edit", command, "--project", project, "--scene", "main", *pairs)
    return json.loads(out[out.index("{"):])


def asset_id(path):
    out = run("assets", "id", path, "--project", project)
    m = re.search(r"[0-9a-f]{16}", out)
    assert m, "no asset id for %s: %s" % (path, out)
    return m.group(0)


def read_glb(path):
    with open(path, "rb") as f:
        data = f.read()
    size = struct.unpack("<I", data[12:16])[0]
    return json.loads(data[20:20 + size])


def pictures(path):
    """The images a .glb holds, as their files' bytes."""
    with open(path, "rb") as f:
        data = f.read()
    glb = read_glb(path)
    views = [glb["bufferViews"][image["bufferView"]] for image in glb.get("images", [])]
    binary = 28 + struct.unpack("<I", data[12:16])[0]
    return [data[binary + view.get("byteOffset", 0):][:view["byteLength"]] for view in views]


def joint_names(glb):
    return [[glb["nodes"][j]["name"] for j in skin["joints"]] for skin in glb.get("skins", [])]


def skinned_nodes(glb):
    return {n["name"]: glb["skins"][n["skin"]]["name"] for n in glb["nodes"] if "skin" in n}


def placement(glb):
    """name -> (parent's name, translation, rotation, scale)"""
    parents = {c: n["name"] for n in glb["nodes"] for c in n.get("children", [])}
    return {n["name"]: (parents.get(i), [*n.get("translation", (0, 0, 0)), *n.get("rotation", (0, 0, 0, 1)), *n.get("scale", (1, 1, 1))]) for i, n in enumerate(glb["nodes"])}


def clips(path):
    """clip name -> (node's name, path) -> (interpolation, key times, values)"""
    with open(path, "rb") as f:
        data = f.read()
    glb, binary = read_glb(path), 28 + struct.unpack("<I", data[12:16])[0]

    def floats(index):
        accessor = glb["accessors"][index]
        at = binary + glb["bufferViews"][accessor["bufferView"]].get("byteOffset", 0) + accessor.get("byteOffset", 0)
        return struct.unpack_from("<%df" % (accessor["count"] * {"SCALAR": 1, "VEC3": 3, "VEC4": 4}[accessor["type"]]), data, at)

    out = {}
    for clip in glb.get("animations", []):
        for channel in clip["channels"]:
            sampler, target = clip["samplers"][channel["sampler"]], channel["target"]
            out.setdefault(clip["name"], {})[glb["nodes"][target["node"]]["name"], target["path"]] = (sampler.get("interpolation", "LINEAR"), floats(sampler["input"]), floats(sampler["output"]))
    return out


def take_slot(holder, action):
    """An action's only slot; Blender before 4.4 has none."""
    if hasattr(holder, "action_slot"):
        holder.action_slot = action.slots[0]


def held(collection):
    """What an open leaves behind: the collection's objects with their data, and every mesh, armature, material and object of the file."""
    kinds = (bpy.data.objects, bpy.data.meshes, bpy.data.armatures, bpy.data.materials)
    return sorted((ob.name, ob.type, ob.data.name if ob.data else "") for ob in collection.all_objects), [sorted(b.name for b in kind) for kind in kinds]


shutil.rmtree(project, ignore_errors=True)
run("scene", "project-create", project, "bridge")
os.makedirs(os.path.join(project, "assets", "greybox"), exist_ok=True)
shutil.copyfile(fixture, os.path.join(project, "assets", "greybox", "room.glb"))
run("assets", "scan", "--project", project)
before = asset_id("greybox/room.glb")
entity = edit("entity.create", "name=Room")["created"]
edit("component.add", "id=" + entity, "type=MeshRenderer")
edit("property.set", "id=" + entity, "type=MeshRenderer", "field=mesh", 'value="%s"' % before)
opened = edit("blender.open", "id=" + entity, "launch=false")
assert opened["asset_id"] == before and opened["target"] == "assets/greybox/room.glb", opened

model = read_glb(os.path.join(opened["exchange"], "model.glb"))
joints = {name for skin in joint_names(model) for name in skin}
assert joints, "the fixture's exchange has no skin"
jage_bridge.register()
collection = jage_bridge.open_exchange(opened["exchange"])
meshes = [ob for ob in collection.all_objects if ob.type == "MESH"]
assert meshes, "the exchange imported no mesh"
vertices = sum(len(ob.data.vertices) for ob in meshes)
print("return-check opened: objects=%d meshes=%d vertices=%d" % (len(collection.all_objects), len(meshes), vertices))
# a node is an object and a joint is a bone: Blender's bone shape is neither
assert {ob.name for ob in collection.all_objects} == {n["name"] for n in model["nodes"]} - joints, sorted(ob.name for ob in collection.all_objects)
first = held(collection)
again = edit("blender.open", "id=" + entity, "launch=false")
jage_bridge.watch_exchanges()  # what the running Blender's timer does: a newer revision re-imports
collection = jage_bridge.exchange_collection(before)
assert again["revision"] == 2 and collection["jage_revision"] == 2, "the second open did not update the opened collection"
assert held(collection) == first, "the second open left %s, the first %s" % (held(collection), first)
# Bug: a newer revision that does not read was tried again every second and nobody was told. It is said once, the opened model stays, and mended files open.
paths = [os.path.join(opened["exchange"], name) for name in ("bridge.json", "model.glb")]
whole = [open(path, "rb").read() for path in paths]
newer = dict(json.loads(whole[0]), revision=3)
told, tell = [], jage_bridge.tell
jage_bridge.tell = told.append
try:
    open(paths[1], "wb").write(whole[1][:40])
    open(paths[0], "w", encoding="utf-8").write(json.dumps(newer))
    looks = []
    for _ in range(4):
        assert jage_bridge.watch_exchanges() == 1.0
        looks.append(len(told))
    assert looks == [0, 1, 1, 1] and paths[1] in told[0] and collection.name in told[0], (looks, told)
    assert held(collection) == first and collection["jage_revision"] == 2, "a damaged revision changed the opened model"
    open(paths[1], "wb").write(whole[1])
    jage_bridge.watch_exchanges()
    collection = jage_bridge.exchange_collection(before)
    assert collection["jage_revision"] == 3 and len(told) == 1 and not jage_bridge.damaged_exchanges, (collection["jage_revision"], told)
    assert held(collection) == first, "the mended revision left %s, the first %s" % (held(collection), first)
finally:
    jage_bridge.tell = tell
# the importer's module by its name of today, by the one before Blender 4.3, and by neither: a refusal that leaves the opened model
places = ["io_scene_gltf2.blender.imp." + name for name in ("animation", "gltf2_blender_animation")]
known = {place: sys.modules.get(place) for place in places}
importer = types.SimpleNamespace(BlenderAnimation=type("BlenderAnimation", (), {"restore_animation": staticmethod(lambda *_: "plays")}))
try:
    for place in places:
        sys.modules.update({other: importer if other == place else None for other in places})
        with jage_bridge.no_clip_playing():
            assert importer.BlenderAnimation.restore_animation() is None, "%s plays the first clip" % place
        assert importer.BlenderAnimation.restore_animation() == "plays", "%s was not put back" % place
    sys.modules.update(dict.fromkeys(places))
    refused = ""
    try:
        jage_bridge.open_exchange(opened["exchange"])
    except RuntimeError as e:
        refused = str(e)
finally:
    for place, module in known.items():
        if module is None:
            sys.modules.pop(place, None)
        else:
            sys.modules[place] = module
assert "cannot leave the clips still" in refused and held(collection) == first, "without an importer: %r, and %s is left" % (refused, held(collection))
meshes = [ob for ob in collection.all_objects if ob.type == "MESH"]
for ob in meshes:
    for v in ob.data.vertices:
        v.co.z += 0.5  # Blender's up: the model rises half a metre
bpy.context.scene["note"] = "the user's own"
written = jage_bridge.send_back(collection)
assert os.path.samefile(written, os.path.join(project, "assets", "greybox", "room.glb")), written
sent = read_glb(written)
assert sent["scenes"][0]["extras"] == {"note": "the user's own"}, "sent back the scene's properties %s" % sent["scenes"][0]["extras"]
with open(written, "rb") as f:
    assert os.path.abspath(project).encode() not in f.read(), "the sent model names the sender's project folder"
# the startup scene has a Cube of its own, so Blender numbered the model's
for kind in ("meshes", "materials"):
    names = sorted(entry["name"] for entry in sent[kind])
    assert names == sorted(entry["name"] for entry in model[kind]), "sent back the %s %s" % (kind, names)
assert held(collection) == first, "sending back left %s" % (held(collection),)
assert joint_names(sent) == joint_names(model) and skinned_nodes(sent) == skinned_nodes(model), "sent back the skins %s on %s" % (joint_names(sent), skinned_nodes(sent))
source, kept = clips(fixture), clips(written)
assert source and {name: channels.keys() for name, channels in kept.items()} == {name: channels.keys() for name, channels in source.items()}, "sent back the clips %s" % {name: list(channels) for name, channels in kept.items()}
for name, channels in source.items():
    for at, (interpolation, times, values) in channels.items():
        got = kept[name][at]
        near = got[0] == interpolation and all(len(a) == len(b) and all(abs(x - y) < 1e-4 for x, y in zip(a, b)) for a, b in zip((times, values), got[1:]))
        assert near, "clip %s changed %s from %s to %s" % (name, at, (interpolation, times, values), got)
was, now = placement(model), placement(sent)
assert now.keys() == was.keys(), "sent back the nodes %s" % sorted(now)
for name, (parent, values) in was.items():
    assert now[name][0] == parent and all(abs(a - b) < 1e-5 for a, b in zip(values, now[name][1])), "%s moved from %s to %s" % (name, (parent, values), now[name])

run("assets", "scan", "--project", project)
after = asset_id("greybox/room.glb")
assert after == before, "the asset id changed from %s to %s" % (before, after)
info = run("model-info", os.path.join(project, "assets", "greybox", "room.glb"))
validate = run("scene", "validate", project, "main")
assert "issue" not in validate.lower() or "0 issues" in validate.lower(), validate
print("return-check sent back: asset %s kept, %s" % (after, info.strip().splitlines()[0] if info.strip() else ""))

# over an FBX asset: Blender's exporter names each image by its absolute path, omits leaf bones and keeps the glTF node rotations
# the crate's image with a tint, on the nodes the glTF importer makes for one
painted = next(m for m in bpy.data.materials if m.name.startswith("CrateMaterial") and m.node_tree)
nodes, links = painted.node_tree.nodes, painted.node_tree.links
base = next(n for n in nodes if n.type == "BSDF_PRINCIPLED").inputs["Base Color"]
mix = nodes.new("ShaderNodeMix")
mix.data_type, mix.blend_type, mix.inputs[0].default_value = "RGBA", "MULTIPLY", 1
links.new(base.links[0].from_socket, mix.inputs[6])
mix.inputs[7].default_value = (0.5, 1, 1, 1)
links.new(mix.outputs[2], base)
collection["jage_target"] = "assets/greybox/deck.fbx"
with open(jage_bridge.send_back(collection), "rb") as f:
    data = f.read()
assert b"\x00\x01Video" in data and os.path.abspath(project).encode() not in data, "the sent FBX has no image or names the sender's project folder"
run("assets", "scan", "--project", project)
fbx_open = edit("blender.open", "path=greybox/deck.fbx", "launch=false")
fbx_first = placement(read_glb(os.path.join(fbx_open["exchange"], "model.glb")))
assert fbx_first.keys() == was.keys(), "the unposed FBX holds the nodes %s" % sorted(fbx_first)
for name, (parent, values) in was.items():
    dot = abs(sum(a * b for a, b in zip(values[3:7], fbx_first[name][1][3:7])))
    assert 1 - dot < 1e-5, "%s rotation is %s in the unposed FBX, %s in the glTF" % (name, fbx_first[name], (parent, values))
report = run("model-info", os.path.join(project, "assets", "greybox", "deck.fbx"))
for name, channels in source.items():
    length = max(times[-1] for _, times, _ in channels.values()) - min(times[0] for _, times, _ in channels.values())
    found = re.findall(r"clip %s: ([0-9.]+) s" % re.escape(name), report)
    assert len(found) == 1 and abs(float(found[0]) - length) < 0.05, "the sent FBX holds %s for %s of %.2f s" % (found, name, length)

# a clip lengthened in Blender arrives whole, and a new action keeps its name on the tracks Blender's stash and push down make
rig = next(ob for ob in collection.all_objects if ob.type == "ARMATURE")
frames = bpy.context.scene.render.fps
waiting = rig.animation_data.nla_tracks["Wave"].strips[0]
clip = rig.animation_data.action = waiting.action
take_slot(rig.animation_data, clip)
for name, track_name in (("Jump", "[Action Stash]"), ("Duck", "NlaTrack")):
    action = clip.copy()
    action.name = name
    track = rig.animation_data.nla_tracks.new()
    track.name = track_name
    take_slot(track.strips.new(name, 1, action), action)
start = clip.frame_range[0]
rig.pose.bones["Root"].location.x += 1
rig.pose.bones["Root"].keyframe_insert("location", frame=start + 3 * frames)
door = bpy.data.actions.new("Door")
crate = next(ob for ob in collection.all_objects if ob.name == "Crate")
crate.animation_data_create().action = door
crate.keyframe_insert("location", frame=1)
crate.location.z += 2
crate.keyframe_insert("location", frame=1 + frames)

# a lid at height 0 with two stashed clips, the last of them open, and a thumb bent in the pose that no clip keys
lid = bpy.data.objects.new("Lid", None)
collection.objects.link(lid)
for name, (low, high), length in (("Close", (1, 0), 10.5), ("Open", (0, 1), 6)):
    lid.animation_data_create().action = bpy.data.actions.new(name)
    for frame, height in ((1, low), (1 + length, high)):
        lid.location.z = height
        lid.keyframe_insert("location", frame=frame)
    track, action = lid.animation_data.nla_tracks.new(), lid.animation_data.action
    track.name, track.mute = "[Action Stash]", True
    take_slot(track.strips.new(name, 1, action), action)
    lid.animation_data.action = None
lid.location.z = 0
bpy.context.view_layer.objects.active = rig
bpy.ops.object.mode_set(mode="EDIT")
root, thumb = rig.data.edit_bones["Root"], rig.data.edit_bones.new("Thumb")
thumb.head, thumb.tail, thumb.roll, thumb.parent = root.tail, root.tail + root.vector, root.roll, root
bpy.ops.object.mode_set(mode="OBJECT")
rig.pose.bones["Thumb"].rotation_mode = "QUATERNION"
rig.pose.bones["Thumb"].rotation_quaternion = (0.5 ** 0.5, 0.5 ** 0.5, 0, 0)


def state():
    """What the artist sees and what a send may touch."""
    data = rig.animation_data
    poses = [[round(x, 5) for x in (*p.location, *p.rotation_quaternion, *p.scale)] for ob in collection.all_objects for p in (ob, *(ob.pose.bones if ob.pose else ()))]
    actions = [(ob.name, ob.animation_data.action, getattr(ob.animation_data, "action_slot", None), ob.animation_data.use_nla) for ob in collection.all_objects if ob.animation_data]
    tracks = [(t.name, t.mute, t.is_solo, [(s.name, s.mute, s.frame_start, s.frame_end) for s in t.strips]) for t in data.nla_tracks]
    active = bpy.context.view_layer.objects.active
    scene = bpy.context.scene
    return poses, actions, tracks, data.use_tweak_mode, data.nla_tracks.active, sorted(ob.name for ob in bpy.context.selected_objects), active, active.mode, scene.frame_current, scene.frame_subframe


# as an artist may leave it: a starred track, the crate's NLA off, posing in tweak mode between two frames
for ob in bpy.context.view_layer.objects:
    ob.select_set(ob == rig)
bpy.context.view_layer.objects.active = rig
bpy.ops.object.mode_set(mode="POSE")
jump, duck = (next(t for t in rig.animation_data.nla_tracks if t.strips[0].name == name) for name in ("Jump", "Duck"))
crate.animation_data.use_nla = False
rig.animation_data.nla_tracks.active = duck
duck.strips[0].select = True
rig.animation_data.use_tweak_mode = True
jump.is_solo = True
bpy.context.scene.frame_set(7, subframe=0.5)
assert rig.animation_data.use_tweak_mode and jump.is_solo and rig.mode == "POSE", "the scene is not set up"
left = state()
jage_bridge.send_back(collection)
assert base.links[0].from_node == mix and mix.inputs[6].links[0].from_node.type == "TEX_IMAGE", "the send back left the crate's nodes changed"
assert state() == left, "the send back left %s, not %s" % (state(), left)
move_files = jage_bridge.move_files


def fail(*_):
    raise OSError("simulated")


jage_bridge.move_files = fail
bpy.context.scene.jage.allow_loss = True
for target in ("deck.fbx", "room.glb"):
    collection["jage_target"] = "assets/greybox/" + target
    try:
        jage_bridge.send_back(collection)
    except OSError:
        pass
    assert state() == left, "the failed send back over %s left %s, not %s" % (target, state(), left)
collection["jage_target"] = "assets/greybox/deck.fbx"
bpy.context.scene.jage.allow_loss = False
jage_bridge.move_files = move_files

# a field that cannot be written is reported, and the rest is put back all the same
set_value, reports = jage_bridge.set_value, []


def locked(block, path, value):
    if block == crate and path == "scale":
        raise AttributeError("simulated: read-only")
    set_value(block, path, value)


jage_bridge.set_value = locked
collection["jage_target"] = "assets/greybox/locked.glb"
done = jage_bridge.JAGE_OT_send_back.execute(types.SimpleNamespace(report=lambda kind, text: reports.append((kind, text))), types.SimpleNamespace(collection=collection))
jage_bridge.set_value = set_value
collection["jage_target"] = "assets/greybox/deck.fbx"
assert done == {"FINISHED"} and state() == left, "one locked field left %s, not %s" % (state(), left)
assert any(kind == {"WARNING"} and "scale of Crate" in text for kind, text in reports), reports
report = run("model-info", os.path.join(project, "assets", "greybox", "deck.fbx"))
sent = {name: float(length) for name, length in re.findall(r"clip (.+): ([0-9.]+) s", report)}
assert sent.keys() == {"Wave", "Jump", "Duck", "Door", "Close", "Open"} and abs(sent["Close"] - 10.5 / frames) < 0.01 and abs(sent["Wave"] - 3) < 0.05 and sent["Jump"] < 2, "the sent FBX holds the clips %s" % sent

# every round trip of an FBX keeps each clip once with its own motion, though a take holds a key of every object at every frame
run("assets", "scan", "--project", project)


def travel(channels, node):
    values = channels[node, "translation"][2]
    return max(max(values[k::3]) - min(values[k::3]) for k in range(3))


bpy.context.scene.frame_set(5)
stood, placed, extents, drawn = [], [], [], pictures(fixture)
assert len(drawn) == 1, "the fixture holds %d pictures" % len(drawn)
for trip in range(3):
    opened = edit("blender.open", "path=greybox/deck.fbx", "launch=false")
    placed.append(placement(read_glb(os.path.join(opened["exchange"], "model.glb"))))
    # Bug: the FBX named a file for an image that lies in the model only, so the texture was lost, and from Blender 4.5 the asset did not import
    told, sent = edit("asset.report", "path=greybox/deck.fbx"), read_glb(os.path.join(opened["exchange"], "model.glb"))
    tints = [m["pbrMetallicRoughness"].get("baseColorFactor") for m in sent["materials"] if "baseColorTexture" in m["pbrMetallicRoughness"]]
    assert len(tints) == 1 and all(abs(a - b) < 1e-3 for a, b in zip(tints[0], (0.5, 1, 1, 1))), "after %d trips the crate's image has the tint %s" % (trip, tints)
    assert told["imported"] and not told["issues"] and pictures(os.path.join(opened["exchange"], "model.glb")) == drawn, "after %d trips the FBX has the pictures %s: %s" % (
        trip, [len(p) for p in pictures(os.path.join(opened["exchange"], "model.glb"))], {key: told.get(key) for key in ("imported", "issues", "textures")})
    extents.append(told["bounds"])
    print("return-check deck.fbx after %d untouched trips: %s, bounds %s" % (trip, {name: [round(x, 3) for x in values[3:7]] for name, (_, values) in placed[-1].items()}, extents[-1]))
    if trip == 2:
        break
    exchange = clips(os.path.join(opened["exchange"], "model.glb"))
    moved = {name: tuple(round(travel(channels, node), 2) for node in ("Root", "Crate", "Lid")) for name, channels in exchange.items()}
    assert moved == {"Wave": (1, 0, 0), "Jump": (0, 0, 0), "Duck": (0, 0, 0), "Door": (0, 2, 0), "Close": (0, 0, 1), "Open": (0, 0, 1)}, "the FBX moves the rig, the crate and the lid by %s" % moved
    bent = {name: round(abs(channels["Thumb", "rotation"][2][3]), 3) for name, channels in exchange.items()}
    assert set(bent.values()) == {0.707}, "the thumb no clip keys stands at %s" % bent
    rests = [node.get("translation", [0, 0, 0]) for node in read_glb(os.path.join(opened["exchange"], "model.glb"))["nodes"] if node["name"] == "Lid"]
    assert max(map(abs, rests[0])) < 1e-4, "the lid rests at %s" % rests
    nodes = {node["name"]: node for node in read_glb(os.path.join(opened["exchange"], "model.glb"))["nodes"]}
    stood.append([nodes["Crate"].get("translation", [0, 0, 0]), nodes["Lid"].get("translation", [0, 0, 0]), nodes["Tip"].get("rotation", [0, 0, 0, 1])])
    jage_bridge.send_back(jage_bridge.open_exchange(opened["exchange"]))
    run("assets", "scan", "--project", project)
assert all(abs(a - b) < 1e-3 for first, second in zip(*stood) for a, b in zip(first, second)), "an untouched round trip moved the crate, the lid or the tip: %s" % stood
# a node keeps its name, its parent and its rotation, which is the glTF's: the turn from Blender's Z up is in the vertices
def turn(values, others):
    return 1 - abs(sum(a * b for a, b in zip(values[3:7], others[3:7])))


assert placed[0].keys() == was.keys() | {"Lid", "Thumb"}, "the sent FBX holds the nodes %s" % sorted(placed[0])
for name, (parent, values) in placed[0].items():
    assert name not in was or name == "Tip" or turn(was[name][1], values) < 1e-5, "%s is %s in the FBX, %s in the glTF" % (name, (parent, values), was[name])
    for later in placed[1:]:
        assert later.keys() == placed[0].keys() and later[name][0] == parent and turn(later[name][1], values) < 1e-5, "%s went from %s to %s over untouched round trips" % (name, (parent, values), later.get(name))
assert all(abs(a - b) < 1e-3 for later in extents[1:] for end in ("min", "max") for a, b in zip(extents[0][end], later[end])), "the FBX grew or turned: %s" % extents

# what the round trip cannot carry is named and the asset stays: a clip with a channel of a wrong size, a shape deleted in Blender; a kept shape goes back
broken = read_glb(fixture)
broken["animations"][0]["channels"][0]["target"]["path"] = "rotation"
shaped = broken["meshes"][0]
shaped["primitives"][0]["targets"] = [{"POSITION": shaped["primitives"][0]["attributes"]["POSITION"]}] * 2
shaped["extras"] = {"targetNames": ["Grow", "Swell"]}
shaped["weights"] = [0.25, 0]
with open(fixture, "rb") as f:
    data = f.read()
binary = data[20 + struct.unpack("<I", data[12:16])[0]:]
text = json.dumps(broken).encode()
text += b" " * (-len(text) % 4)
mask = os.path.join(project, "assets", "greybox", "mask.glb")
data = b"glTF" + struct.pack("<III", 2, 20 + len(text) + len(binary), len(text)) + b"JSON" + text + binary
with open(mask, "wb") as f:
    f.write(data)
run("assets", "scan", "--project", project)
opened = edit("blender.open", "path=greybox/mask.glb", "launch=false")
assert opened["lost_clips"] == list(source), opened
masked = jage_bridge.open_exchange(opened["exchange"])
keys = [ob for ob in masked.all_objects if ob.type == "MESH" and ob.data.shape_keys]
assert keys and [k.name for k in keys[0].data.shape_keys.key_blocks][1:] == ["Grow", "Swell"], "the shapes did not reach Blender"
keys[0].shape_key_remove(keys[0].data.shape_keys.key_blocks["Swell"])
refused = ""
try:
    jage_bridge.send_back(masked)
except RuntimeError as e:
    refused = str(e)
with open(mask, "rb") as f:
    assert f.read() == data, "the send back replaced the asset it named losses for"
assert all(name in refused for name in source) and "the morph shapes of " + shaped["name"] in refused, refused
# Send back with losses replaces the file and reports the clips and shapes that were lost.
loss_reports = []
bpy.context.scene.jage.allow_loss = True
done = jage_bridge.JAGE_OT_send_back.execute(
    types.SimpleNamespace(report=lambda kind, text: loss_reports.append((kind, text))),
    types.SimpleNamespace(collection=masked),
)
assert done == {"FINISHED"}, (done, loss_reports)
assert any(all(name in text for name in source) and "the morph shapes of " + shaped["name"] in text for _, text in loss_reports), loss_reports
assert not bpy.context.scene.jage.allow_loss, "the allowance outlived its send"
with open(mask, "rb") as f:
    assert f.read() != data, "allow_loss did not replace the asset"
back = read_glb(mask)
grown = next(mesh for mesh in back["meshes"] if mesh["name"] == shaped["name"])
bounds = back["accessors"][grown["primitives"][0]["targets"][0]["POSITION"]]
assert grown["extras"]["targetNames"] == ["Grow"] and any(bounds["max"]) and abs(grown["weights"][0] - 0.25) < 1e-6, grown

# A missing or damaged exchange: Open names the file. A send names it too and keeps the asset; with losses allowed it sends the edits all the same.
for label, corrupt in (
    ("bridge.json", lambda d: os.remove(os.path.join(d, "bridge.json"))),
    ("bridge.json", lambda d: open(os.path.join(d, "bridge.json"), "wb").write(b"{broken")),
    ("model.glb", lambda d: os.remove(os.path.join(d, "model.glb"))),
    ("model.glb", lambda d: open(os.path.join(d, "model.glb"), "wb").write(b"glTF\x02\x00\x00\x00\x40")),
):
    bad_dir = tempfile.mkdtemp(prefix="jage-bad-exchange-")
    try:
        shutil.copytree(opened["exchange"], bad_dir, dirs_exist_ok=True)
        corrupt(bad_dir)
        open_reports = []
        res = jage_bridge.JAGE_OT_open_from_jage.execute(
            types.SimpleNamespace(directory=bad_dir, report=lambda kind, text: open_reports.append((kind, text))),
            bpy.context,
        )
        assert res == {"CANCELLED"} and any(k == {"ERROR"} and label in t and "open the asset from JAGE again" in t for k, t in open_reports), (label, res, open_reports)
        prev_exchange = masked["jage_exchange"]
        masked["jage_exchange"] = bad_dir
        try:
            send_reports = []
            res = jage_bridge.JAGE_OT_send_back.execute(
                types.SimpleNamespace(report=lambda kind, text: send_reports.append((kind, text))),
                types.SimpleNamespace(collection=masked),
            )
            assert res == {"CANCELLED"} and any(k == {"ERROR"} and label in t and "turn on Send back with losses" in t and "open the asset" not in t for k, t in send_reports), (label, res, send_reports)
            before = os.stat(mask).st_mtime_ns
            bpy.context.scene.jage.allow_loss = True
            send_reports.clear()
            res = jage_bridge.JAGE_OT_send_back.execute(
                types.SimpleNamespace(report=lambda kind, text: send_reports.append((kind, text))),
                types.SimpleNamespace(collection=masked),
            )
            assert res == {"FINISHED"} and any(k == {"WARNING"} and label in t and "not known in full" in t for k, t in send_reports), (label, res, send_reports)
            assert os.stat(mask).st_mtime_ns != before, "the allowed send left the asset as it was"
        finally:
            masked["jage_exchange"] = prev_exchange
    finally:
        shutil.rmtree(bad_dir, ignore_errors=True)

# What a crashed send left is swept on the next send; earlier files of an asset stay and are reported, a live send's folder is left alone.
staging_root = os.path.join(project, ".jage", "bridge-staging")
os.makedirs(staging_root, exist_ok=True)
stale_empty = os.path.join(staging_root, "send-crashed-empty")
stale_kept = os.path.join(staging_root, "send-crashed-replaced")
live = os.path.join(staging_root, "send-%d-live" % os.getppid())
os.makedirs(live, exist_ok=True)
os.makedirs(stale_empty, exist_ok=True)
os.makedirs(os.path.join(stale_kept, "replaced"), exist_ok=True)
with open(os.path.join(stale_empty, "half.glb"), "wb") as f:
    f.write(b"partial")
with open(os.path.join(stale_kept, "replaced", "earlier.glb"), "wb") as f:
    f.write(b"earlier")
swept = []
done = jage_bridge.JAGE_OT_send_back.execute(types.SimpleNamespace(report=lambda kind, text: swept.append((kind, text))), types.SimpleNamespace(collection=collection))
assert done == {"FINISHED"} and any(k == {"WARNING"} and os.path.join(stale_kept, "replaced") in t for k, t in swept), (done, swept)
assert os.path.isdir(live), "the staging folder of a live process was swept"
os.rmdir(live)
assert not os.path.exists(stale_empty), "abandoned staging folder without replaced files stayed"
assert os.path.isfile(os.path.join(stale_kept, "replaced", "earlier.glb")), "staging folder holding earlier replaced files was removed"

# an image outside the project goes in by its file name, one inside relative to the asset
outside = os.path.join(os.path.dirname(os.path.abspath(project)), "sender-pictures")
os.makedirs(outside, exist_ok=True)
node = next(n for ob in collection.all_objects if ob.type == "MESH" for mat in ob.data.materials for n in mat.node_tree.nodes if n.type == "TEX_IMAGE")
packed = node.image
for folder, name in ((outside, "bark.png"), (os.path.join(project, "assets", "greybox"), "moss.png")):
    shutil.copyfile(os.path.join(os.path.dirname(fixture), "crate_albedo.png"), os.path.join(folder, name))
    node.image = bpy.data.images.load(os.path.join(folder, name))
    with open(jage_bridge.send_back(collection), "rb") as f:
        data = f.read()
    named = set(re.findall(rb"[^\x00-\x1f]*" + re.escape(name.encode()), data)) - {name.encode()}
    assert name.encode() in data and not named, "the sent FBX names the image %s" % named
node.image = packed

# a greybox: blender.open on a CSG combine bakes it and opens the baked model; the send-back keeps the baked asset's id
combine = edit("csg.combine.create", "name=Hut")["created"]
edit("csg.brush.create", "parent=" + combine, "shape=Box", "size=[4,3,4]")
edit("csg.brush.create", "parent=" + combine, "shape=Box", "operation=Subtract", "size=[1,2,1]", "position=[0,-0.5,2]")
hut = edit("blender.open", "id=" + combine, "launch=false")
baked = hut["baked"]["asset"]
assert hut["asset_id"] == baked and hut["target"].startswith("assets/"), hut
greybox = jage_bridge.open_exchange(hut["exchange"])
faces = sum(len(ob.data.polygons) for ob in greybox.all_objects if ob.type == "MESH")
assert faces > 12, "the greybox imported %d faces" % faces
jage_bridge.send_back(greybox)
run("assets", "scan", "--project", project)
assert asset_id(hut["target"][len("assets/"):]) == baked, "the baked greybox lost its asset id"
print("return-check greybox: baked %s opened with %d faces and sent back" % (baked, faces))
print("return-test-ok")
