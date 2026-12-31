# JAGE Blender bridge: the shipped export profile and the add-on with
# "send selection", "send collection as prefab", reference-size tooling, pre-send checks (a character's rig through
# `jage anim avatar`), and the return direction: "Open from JAGE" and "Send back to JAGE" over the editor's exchange folder.
# Install: Edit > Preferences > Add-ons > Install from Disk, pick this folder zipped, or symlink the
# folder into Blender's scripts/addons. Version follows the engine's manual chapter 10.
bl_info = {
    "name": "JAGE Bridge",
    "author": "SilentFuture",
    "version": (1, 7, 0),
    "blender": (4, 2, 0),
    "location": "3D Viewport > Sidebar > JAGE",
    "description": "Send selections and collections to a JAGE project's watched assets folder as glTF",
    "category": "Import-Export",
}

import os
import re
import json
import math
import shutil
import subprocess
import contextlib
import errno
import importlib
import struct
import sys
import tempfile
import bpy
import mathutils
from bpy.props import StringProperty, BoolProperty, FloatProperty

# The export profile: one glTF per sent object or collection, Y up, +X forward as glTF defines it,
# tangents, UVs, normals, skins and animations, textures copied next to the file with their
# original names so the watcher assigns stable ids. Nothing in the source scene is modified.
EXPORT_PROFILE = dict(
    export_format="GLTF_SEPARATE",
    export_yup=True,
    export_tangents=True,
    export_texcoords=True,
    export_normals=True,
    export_materials="EXPORT",
    export_image_format="AUTO",
    export_apply=True,
    export_animations=True,
    export_skins=True,
    export_morph=True,
    export_extras=True,
    export_keep_originals=False,
)

REFERENCE_SIZES = {  # metres, the pre-send sanity ladder
    "prop": (0.05, 5.0),
    "character": (1.2, 2.5),
    "vehicle": (2.0, 15.0),
    "building": (3.0, 60.0),
    "terrain-piece": (10.0, 500.0),
}


def slug(name):
    s = re.sub(r"[^A-Za-z0-9._-]+", "-", name).strip("-")
    return s or "object"


class JageSettings(bpy.types.PropertyGroup):
    project_root: StringProperty(name="Project", subtype="DIR_PATH", description="The JAGE project folder (holds assets/)")
    subfolder: StringProperty(name="Folder", default="models", description="Folder below assets/ the sends land in")
    size_class: StringProperty(name="Size class", default="prop", description="prop, character, vehicle, building or terrain-piece")
    check_scale: BoolProperty(name="Check scale", default=True, description="Refuse sends whose bounds fall outside the size class")
    check_unapplied: BoolProperty(name="Check transforms", default=True, description="Warn on unapplied scale on sent objects")
    check_rig: BoolProperty(name="Check rig", default=True, description="Refuse character sends whose rig does not map to the humanoid profile (jage anim avatar on the exported file)")
    allow_loss: BoolProperty(name="Send back with losses", default=False, description="Replace the asset once even when the send back names clips or morph shapes it would lose")
    jage_executable: StringProperty(name="JAGE executable", subtype="FILE_PATH", description="The jage the rig check runs; empty: JAGE_BIN, the installed engine this add-on came with, then the PATH")
    rig_status: StringProperty(name="Rig", default="", description="The last rig check's line")
    rig_ok: BoolProperty(name="Rig ok", default=False, description="Whether the last rig check passed")
    reference_height: FloatProperty(name="Reference height", default=1.8, min=0.1, max=100.0, description="Height of the reference figure placed by the reference tool")


def assets_dir(settings):
    root = bpy.path.abspath(settings.project_root)
    if not root or not os.path.isdir(root):
        return None
    return os.path.join(root, "assets", settings.subfolder)


def bounds_of(objects):
    xs, ys, zs = [], [], []
    for ob in objects:
        if ob.type != "MESH":
            continue
        for corner in ob.bound_box:
            world = ob.matrix_world @ mathutils.Vector(corner)
            xs.append(world.x); ys.append(world.y); zs.append(world.z)
    if not xs:
        return None
    return (max(xs) - min(xs), max(ys) - min(ys), max(zs) - min(zs))


def find_jage(settings):
    """The jage executable: the panel's, JAGE_BIN, the installed engine the add-on ships with (share/jage/blender beside bin/), the PATH."""
    named = bpy.path.abspath(settings.jage_executable) if settings.jage_executable else os.environ.get("JAGE_BIN", "")
    if named:
        return named if os.path.isfile(named) else None
    root = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", ".."))
    for exe in ("jage", "jage.exe"):
        candidate = os.path.join(root, "bin", exe)
        if os.path.isfile(candidate):
            return candidate
    return shutil.which("jage")


def wants_rig_check(settings, objects):
    """A character with an armature: the engine checks skinned models only."""
    return settings.check_rig and settings.size_class == "character" and any(ob.type == "ARMATURE" for ob in objects)


def rig_check(settings, path):
    """The engine's rig check of an exported file (jage anim avatar --json): (ok, line), the line as the editor shows it."""
    jage = find_jage(settings)
    if jage is None:
        return False, "the rig check needs jage: set JAGE executable in the panel or JAGE_BIN, or turn off Check rig"
    try:
        run = subprocess.run([jage, "anim", "avatar", path, "--json"], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120,
                             creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    except (OSError, subprocess.TimeoutExpired) as e:
        return False, "the rig check did not run: %s" % e
    try:
        rig = json.loads(run.stdout)["rig"]
    except (ValueError, KeyError, TypeError):
        lines = [l for l in (run.stdout + run.stderr).splitlines() if l.strip()]
        return False, "the rig check failed: %s" % (lines[-1] if lines else "exit code %d" % run.returncode)
    return bool(rig["ok"]), rig["line"]


def read_gltf(path):
    """The JSON of a .gltf or .glb and the chunks behind it (empty for a .gltf)."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"glTF":
        model = json.loads(data)
        if not isinstance(model, dict):
            raise ValueError("expected a JSON object")
        return model, b""
    if len(data) < 20:
        raise ValueError("truncated glb header")
    _, total, size = struct.unpack("<III", data[4:16])
    if data[16:20] != b"JSON" or total < 20 + size or len(data) < total:
        raise ValueError("truncated glb")
    model = json.loads(data[20:20 + size])
    if not isinstance(model, dict):
        raise ValueError("expected a JSON object")
    return model, data[20 + size:]


def export_gltf(path, profile):
    """Blender's exporter on the selection, without the add-on's settings, which it writes as custom properties of the scene."""
    known = bpy.ops.export_scene.gltf.get_rna_type().properties.keys()
    profile = {name: value for name, value in profile.items() if name in known}
    bpy.ops.export_scene.gltf(filepath=path, use_selection=True, **profile)
    model, chunks = read_gltf(path)
    for scene in model.get("scenes", []):
        extras = scene.get("extras", {})
        if extras.pop("jage", None) is not None and not extras:
            del scene["extras"]
    if path.lower().endswith(".gltf"):
        text, head = json.dumps(model, indent="\t", separators=(",", ":"), ensure_ascii=False).encode("utf-8"), b""
    else:
        text = json.dumps(model, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
        text += b" " * (-len(text) % 4)
        head = b"glTF" + struct.pack("<III", 2, 20 + len(text) + len(chunks), len(text)) + b"JSON"
    with open(path, "wb") as f:
        f.write(head + text + chunks)


REST = {"location": (0, 0, 0), "rotation_quaternion": (1, 0, 0, 0), "rotation_axis_angle": (0, 0, 1, 0), "rotation_euler": (0, 0, 0), "scale": (1, 1, 1)}
unrestored = []  # what the last sends could not put back, for the operator's report
earlier_copies = set()  # the folders a sweep kept, for the operator's report


def pose_of(ob, bones=True):
    """(object, data path, value) of its placement and its bones' pose. Paths, as leaving edit mode renews the bones."""
    return [(ob, holder.path_from_id(field), tuple(getattr(holder, field))) for holder in (ob, *(ob.pose.bones if bones and ob.pose else ())) for field in REST]


def animated_values(block):
    """(block, data path, value) of every property an action of the block writes; playing an action leaves its values behind."""
    data = block.animation_data
    actions = [strip.action for track in data.nla_tracks for strip in track.strips] + [data.action] if data is not None else []
    paths = set()
    for action in actions:
        if action is not None:
            bags = [bag for layer in getattr(action, "layers", ()) for strip in layer.strips for bag in strip.channelbags] or [action]
            paths |= {curve.data_path for bag in bags for curve in bag.fcurves}
    values = []
    for path in sorted(paths):
        with contextlib.suppress(ValueError):  # a curve of a bone or property that is gone
            values.append((block, path, value_at(block, path)))
    return values


def value_at(block, path):
    value = block.path_resolve(path)
    return value if isinstance(value, (bool, int, float, str)) else tuple(value)


def set_value(block, path, value):
    if value_at(block, path) == value:
        return
    if path.endswith("]"):  # a custom property
        holder, _, name = path.rpartition("[")
        (block.path_resolve(holder) if holder else block)[bpy.utils.unescape_identifier(name[1:-2])] = value
    else:
        holder, _, name = path.rpartition(".")
        setattr(block.path_resolve(holder) if holder else block, name, value)


def put_back(block, what, write, *args):
    """One step of a restore: what cannot be written is noted, and the next steps go on."""
    try:
        write(*args)
    except (AttributeError, KeyError, ReferenceError, RuntimeError, TypeError, ValueError) as e:
        note = "%s of %s: %s" % (what, block.name, str(e).strip())
        if note not in unrestored:
            unrestored.append(note)


def put_field(block, owner, field, value):
    if getattr(owner, field) != value:
        put_back(block, field, setattr, owner, field, value)


def report_unrestored(operator):
    if unrestored:
        operator.report({"WARNING"}, "not put back after the export: " + "; ".join(unrestored))
        unrestored.clear()
    if earlier_copies:
        operator.report({"WARNING"}, "earlier copies of assets, left by a send that was cut off: %s; copy back what you need, then delete the folder" % ", ".join(sorted(earlier_copies)))
        earlier_copies.clear()


@contextlib.contextmanager
def scene_as_it_was(objects):
    """Object mode, no NLA tweak mode and only `objects` selected for an export, which may play actions and set poses. Afterwards, also after
    an exception, the scene is as the artist left it: frame, poses, actions, NLA tracks, tweak mode, selection, active object and mode.
    Yields a function that puts the frame, poses, actions and tracks back during the export."""
    scene, layer = bpy.context.scene, bpy.context.view_layer
    active, selected = layer.objects.active, [ob for ob in layer.objects if ob.select_get()]
    mode = active.mode if active is not None else "OBJECT"
    frame = scene.frame_current, scene.frame_subframe
    blocks = list(objects) + [ob.data.shape_keys for ob in objects if ob.type == "MESH" and ob.data.shape_keys]
    values = [value for block in blocks for value in animated_values(block)] + [value for ob in objects for value in pose_of(ob)]
    animated = []

    def stand():
        for block, data, _, track, action, slot, use_nla, tracks in animated:
            put_field(block, data, "use_tweak_mode", False)
            put_field(block, data, "action", action)
            if action is not None and hasattr(data, "action_slot"):
                put_field(block, data, "action_slot", slot)  # an assigned action picks a slot by itself
            for t, mute, _ in tracks:
                put_field(block, t, "is_solo", False)
                put_field(block, t, "mute", mute)
            for t in [t for t, _, solo in tracks if solo]:
                put_field(block, t, "is_solo", True)
            put_back(block, "active track", setattr, data.nla_tracks, "active", track)
            put_field(block, data, "use_nla", use_nla)
        scene.frame_set(frame[0], subframe=frame[1])
        for block, path, value in values:
            put_back(block, path, set_value, block, path, value)
        layer.update()

    try:
        if mode != "OBJECT":
            bpy.ops.object.mode_set(mode="OBJECT")
        for block in blocks:
            data = block.animation_data
            if data is not None:
                tweak, track = data.use_tweak_mode, data.nla_tracks.active
                if tweak:
                    data.use_tweak_mode = False
                animated.append((block, data, tweak, track, data.action, getattr(data, "action_slot", None), data.use_nla, [(t, t.mute, t.is_solo) for t in data.nla_tracks]))
        for ob in layer.objects:
            ob.select_set(False)
        for ob in objects:
            ob.select_set(True)
        yield stand
    finally:
        if layer.objects.active is not None and layer.objects.active.mode != "OBJECT":
            put_back(layer.objects.active, "object mode", lambda: bpy.ops.object.mode_set(mode="OBJECT"))
        stand()
        for block, data, tweak, *_ in animated:
            if tweak:
                put_field(block, data, "use_tweak_mode", True)
        for ob in layer.objects:
            put_back(ob, "selection", ob.select_set, ob in selected)
        layer.objects.active = active
        if mode != "OBJECT":
            put_back(active, "mode", lambda: bpy.ops.object.mode_set(mode=mode))


def export_selection(objects, path, profile):
    with scene_as_it_was(objects):
        export_gltf(path, profile)


class NotPutBack(RuntimeError):
    """The staging folder holds the only copy of an asset's earlier file."""


def process_alive(pid):
    if pid <= 0:
        return False
    if sys.platform == "win32":
        import ctypes
        handle = ctypes.windll.kernel32.OpenProcess(0x1000, False, int(pid))
        if not handle:
            return False
        try:
            code = ctypes.c_ulong()
            return bool(ctypes.windll.kernel32.GetExitCodeProcess(handle, ctypes.byref(code))) and code.value == 259
        finally:
            ctypes.windll.kernel32.CloseHandle(handle)
    try:
        os.kill(pid, 0)
        return True
    except OSError as e:
        return e.errno == errno.EPERM


def has_files(folder):
    if not os.path.isdir(folder):
        return False
    for _, _, files in os.walk(folder):
        if files:
            return True
    return False


def sweep_staging(parent):
    """Removes the send-<pid>-* folders of processes that are gone; one that holds replaced files stays and is noted in earlier_copies."""
    try:
        entries = os.listdir(parent)
    except OSError:
        return
    for name in entries:
        full = os.path.join(parent, name)
        if not name.startswith("send-") or not os.path.isdir(full):
            continue
        pid = name.split("-")[1]
        if pid.isdecimal() and process_alive(int(pid)):
            continue
        replaced = os.path.join(full, "replaced")
        if has_files(replaced):
            earlier_copies.add(replaced)
        else:
            shutil.rmtree(full, ignore_errors=True)


@contextlib.contextmanager
def staging_folder(project):
    """Beside assets/ in the project (.jage/bridge-staging), so the move is a rename on one filesystem the watcher does not see.
    What a send that was cut off left is swept first; its name holds the process it belongs to, so a live send is never swept."""
    if project is None:
        staging = tempfile.mkdtemp(prefix="jage-bridge-")
    else:
        parent = os.path.join(project, ".jage", "bridge-staging")
        os.makedirs(parent, exist_ok=True)
        sweep_staging(parent)
        staging = tempfile.mkdtemp(prefix="send-%d-" % os.getpid(), dir=parent)
    keep = False
    try:
        yield staging
    except NotPutBack:
        keep = True
        raise
    finally:
        if not keep:
            shutil.rmtree(staging, ignore_errors=True)


def move_files(staging, folder):
    """The staged files into `folder`, the model last, so the watcher never sees it without its buffer; a failure puts the replaced files back."""
    names = sorted(os.listdir(staging), key=lambda n: n.lower().endswith((".gltf", ".glb", ".fbx")))
    replaced = os.path.join(staging, "replaced")
    os.mkdir(replaced)
    moved = []
    try:
        for name in names:
            target, old = os.path.join(folder, name), os.path.join(replaced, name)
            existed = os.path.exists(target)
            if existed:
                shutil.copy2(target, old)
            os.replace(os.path.join(staging, name), target)
            moved.append((target, old if existed else None))
    except OSError as e:
        stuck = []
        for written, old in moved:
            try:
                if old is None:
                    os.remove(written)
                else:
                    os.replace(old, written)
            except OSError:
                stuck.append(os.path.basename(written))
        if stuck:
            raise NotPutBack("cannot write %s: %s; not put back: %s, the earlier files are in %s" % (target, e.strerror, ", ".join(stuck), replaced)) from e
        if e.errno == errno.EXDEV:
            raise RuntimeError("%s lies on another volume than its project: JAGE reads assets inside the project folder only" % folder) from e
        raise RuntimeError("cannot write %s: %s; the files are as they were" % (target, e.strerror)) from e


def staged_export(context, settings, objects, folder, filename):
    """Exports into a staging folder and runs a character's rig check; the files move to `folder` only when it passes. Returns the problem or None."""
    try:
        with staging_folder(bpy.path.abspath(settings.project_root) if folder is not None else None) as staging:
            staged = os.path.join(staging, filename + ".gltf")
            export_selection(objects, staged, EXPORT_PROFILE)
            if wants_rig_check(settings, objects):
                ok, line = rig_check(settings, staged)
                settings.rig_status = line
                settings.rig_ok = ok
                if not ok:
                    return line
            if folder is not None:
                move_files(staging, folder)
        return None
    except (AttributeError, OSError, RuntimeError) as e:
        return str(e)


def pre_send_checks(settings, objects):
    problems = []
    if settings.check_scale:
        b = bounds_of(objects)
        if b is not None:
            lo, hi = REFERENCE_SIZES.get(settings.size_class, (0.0, 1e9))
            largest = max(b)
            if largest < lo or largest > hi:
                problems.append("largest extent %.2f m is outside the %s range %.2f to %.2f m" % (largest, settings.size_class, lo, hi))
    if settings.check_unapplied:
        for ob in objects:
            if ob.type == "MESH" and any(abs(s - 1.0) > 1e-4 for s in ob.scale):
                problems.append("%s has unapplied scale %.3f %.3f %.3f" % (ob.name, *ob.scale))
    for ob in objects:
        if ob.type == "MESH" and not ob.data.uv_layers:
            problems.append("%s has no UV map" % ob.name)
        if ob.type == "MESH" and any(mat is None for mat in ob.data.materials):
            problems.append("%s has an empty material slot" % ob.name)
    return problems


def export_objects(context, settings, objects, filename):
    target_dir = assets_dir(settings)
    if target_dir is None:
        return None, "set the JAGE project folder first"
    os.makedirs(target_dir, exist_ok=True)
    problems = pre_send_checks(settings, objects)
    if problems:
        return None, "; ".join(problems)
    path = os.path.join(target_dir, filename + ".gltf")
    problem = staged_export(context, settings, objects, target_dir, filename)
    if problem:
        return None, problem
    return path, None


class JAGE_OT_send_selection(bpy.types.Operator):
    bl_idname = "jage.send_selection"
    bl_label = "Send selection"
    bl_description = "Export the selected objects as one glTF into the project's watched assets folder"

    def execute(self, context):
        settings = context.scene.jage
        objects = [ob for ob in context.selected_objects]
        if not objects:
            self.report({"ERROR"}, "nothing selected")
            return {"CANCELLED"}
        name = slug(context.view_layer.objects.active.name if context.view_layer.objects.active else objects[0].name)
        path, error = export_objects(context, settings, objects, name)
        report_unrestored(self)
        if error:
            self.report({"ERROR"}, error)
            return {"CANCELLED"}
        self.report({"INFO"}, "sent %s" % path)
        return {"FINISHED"}


class JAGE_OT_send_collection(bpy.types.Operator):
    bl_idname = "jage.send_collection"
    bl_label = "Send collection as prefab"
    bl_description = "Export every top-level object of the active collection as its own glTF plus a prefab document that keeps the hierarchy"

    def execute(self, context):
        settings = context.scene.jage
        collection = context.collection
        if collection is None or not collection.objects:
            self.report({"ERROR"}, "the active collection is empty")
            return {"CANCELLED"}
        target_dir = assets_dir(settings)
        if target_dir is None:
            self.report({"ERROR"}, "set the JAGE project folder first")
            return {"CANCELLED"}
        prefab_name = slug(collection.name)
        children = []
        for ob in collection.objects:
            if ob.parent is not None and ob.parent.name in collection.objects:
                continue  # exported with its parent
            subtree = [ob] + [c for c in ob.children_recursive]
            name = prefab_name + "-" + slug(ob.name)
            path, error = export_objects(context, settings, subtree, name)
            report_unrestored(self)
            if error:
                self.report({"ERROR"}, "%s: %s" % (ob.name, error))
                return {"CANCELLED"}
            loc, rot, scale = ob.matrix_world.decompose()
            children.append({
                "name": ob.name,
                "model": os.path.basename(path),
                "translation": [loc.x, loc.z, -loc.y],  # Blender Z up to glTF Y up
                "rotation": [rot.x, rot.z, -rot.y, rot.w],
                "scale": [scale.x, scale.z, scale.y],
            })
        prefab = {"type": "prefab", "version": 1, "name": collection.name, "children": children}
        with open(os.path.join(target_dir, prefab_name + ".prefab"), "w", encoding="utf-8") as f:
            json.dump(prefab, f, indent=2)
        self.report({"INFO"}, "sent %d objects and %s.prefab" % (len(children), prefab_name))
        return {"FINISHED"}


class JAGE_OT_reference_figure(bpy.types.Operator):
    bl_idname = "jage.reference_figure"
    bl_label = "Place reference figure"
    bl_description = "Adds a capsule of the reference height next to the selection, so scale is judged against a person"

    def execute(self, context):
        settings = context.scene.jage
        h = settings.reference_height
        cursor = context.scene.cursor.location.copy()
        bpy.ops.mesh.primitive_cylinder_add(radius=0.2, depth=h, location=(cursor.x + 1.0, cursor.y, cursor.z + h / 2))
        ob = context.object
        ob.name = "JAGE reference %.2f m" % h
        ob.display_type = "WIRE"
        ob.hide_render = True
        return {"FINISHED"}


class JAGE_OT_check(bpy.types.Operator):
    bl_idname = "jage.check"
    bl_label = "Pre-send check"
    bl_description = "Runs the pre-send checks on the selection without sending it (a character's rig check exports to a temporary folder)"

    def execute(self, context):
        settings = context.scene.jage
        objects = list(context.selected_objects)
        problems = pre_send_checks(settings, objects)
        if wants_rig_check(settings, objects):
            problem = staged_export(context, settings, objects, None, "rig-check")
            report_unrestored(self)
            if problem:
                problems.append(problem)
        if problems:
            for p in problems:
                self.report({"WARNING"}, p)
            return {"CANCELLED"}
        self.report({"INFO"}, "selection passes the pre-send checks")
        return {"FINISHED"}


# The return direction: JAGE's "Open in Blender" (editor command blender.open) writes an exchange folder,
# <project>/.jage/blender/<asset id>/, with bridge.json (asset id, target asset path, project, name,
# revision) and the model as model.glb. The add-on imports it into a collection that remembers where it
# came from; "Send back to JAGE" writes the collection over the same asset file, so the asset keeps its id
# and every scene reference stays. A running Blender picks up a newer revision of an opened exchange.
SEND_BACK_PROFILE = dict(
    export_format="GLB",
    export_yup=True,
    export_tangents=True,
    export_texcoords=True,
    export_normals=True,
    export_materials="EXPORT",
    export_apply=True,
    export_animations=True,
    export_force_sampling=False,  # keys and interpolation as they are, not one key per frame
    export_optimize_animation_size=False,
    export_merge_animation="NLA_TRACK",
    export_anim_single_armature=False,
    export_extras=True,
)


class Damaged(RuntimeError):
    """A file of an exchange that is missing or cannot be read."""


def damaged(path):
    return Damaged("%s is missing or damaged" % path)


def read_exchange(folder):
    if not folder:
        raise damaged("the exchange folder")
    path = os.path.join(folder, "bridge.json")
    try:
        with open(path, encoding="utf-8") as f:
            info = json.load(f)
    except (OSError, ValueError) as e:
        raise damaged(path) from e
    if not isinstance(info, dict) or not all(isinstance(info.get(k), str) and info.get(k) for k in ("asset_id", "target", "project")):
        raise damaged(path)
    model = info.get("model", "model.glb")
    if not isinstance(model, str) or not model:
        raise damaged(path)
    return info


def read_exchange_model(folder):
    info = read_exchange(folder)
    model_path = os.path.join(folder, info.get("model", "model.glb"))
    try:
        model = read_gltf(model_path)[0]
    except (OSError, ValueError, struct.error, KeyError, TypeError) as e:
        raise damaged(model_path) from e
    return info, model_path, model


def mark(collection, name):
    """What an exchange left on its collection."""
    return collection.get("jage_" + name)


def exchange_collection(asset_id):
    for c in bpy.data.collections:
        if mark(c, "asset_id") == asset_id:
            return c
    return None


def importer_helpers():
    """The bone shapes Blender's glTF importer keeps in a collection of its own, which its exporter leaves out."""
    c = bpy.data.collections.get("glTF_not_exported")
    return set(c.all_objects) if c is not None else set()


def bone_shapes(objects):
    return {bone.custom_shape for ob in objects if ob.type == "ARMATURE" for bone in ob.pose.bones if bone.custom_shape is not None}


def unused_data():
    kinds = (bpy.data.meshes, bpy.data.armatures, bpy.data.materials, bpy.data.images, bpy.data.actions, bpy.data.cameras, bpy.data.lights)
    return {block for kind in kinds for block in kind if block.users == 0}


def clear_import(collection):
    """Removes an earlier import with its bone shapes and data, so the next one gets the model's names without a numbered suffix."""
    unused = unused_data()
    objects = list(collection.objects)
    shapes = bone_shapes(objects) & importer_helpers()
    bpy.data.batch_remove(objects)
    bpy.data.batch_remove(shapes - bone_shapes(bpy.data.objects))
    while left := unused_data() - unused:
        bpy.data.batch_remove(left)


@contextlib.contextmanager
def no_clip_playing():
    """Blender's glTF importer ends by playing the file's first clip, which moves the objects and joints off their own placement. During this
    import it does not: the clips wait on their tracks."""
    player = original = None
    for module in ("animation", "gltf2_blender_animation"):  # the second is its name before Blender 4.3
        with contextlib.suppress(ImportError):
            player = importlib.import_module("io_scene_gltf2.blender.imp." + module).BlenderAnimation
            original = player.__dict__.get("restore_animation")
            break
    if original is None:
        raise RuntimeError("this Blender's glTF importer cannot leave the clips still; open the asset with Blender 4.5")
    player.restore_animation = staticmethod(lambda *_: None)
    try:
        yield
    finally:
        player.restore_animation = original


def open_exchange(folder):
    """Imports an exchange folder into its collection (replacing an earlier import of it); returns the collection."""
    folder = os.path.abspath(folder)
    info, model_path, _ = read_exchange_model(folder)
    sweep_staging(os.path.join(info["project"], ".jage", "bridge-staging"))
    with no_clip_playing():
        collection = exchange_collection(info["asset_id"])
        if collection is None:
            collection = bpy.data.collections.new("JAGE " + info.get("name", info["asset_id"]))
            bpy.context.scene.collection.children.link(collection)
        clear_import(collection)
        before = set(bpy.data.objects)
        bpy.ops.import_scene.gltf(filepath=model_path)
    kept_out = before | importer_helpers()
    for ob in [o for o in bpy.data.objects if o not in kept_out]:
        for c in list(ob.users_collection):
            c.objects.unlink(ob)
        collection.objects.link(ob)
    collection["jage_asset_id"] = info["asset_id"]
    collection["jage_target"] = info["target"]
    collection["jage_project"] = info["project"]
    collection["jage_exchange"] = folder
    collection["jage_revision"] = int(info.get("revision", 1))
    bpy.context.scene.jage.project_root = info["project"]
    if not bpy.app.timers.is_registered(watch_exchanges):
        bpy.app.timers.register(watch_exchanges, first_interval=1.0, persistent=True)
    return collection


damaged_exchanges = {}  # exchange folder -> (what its files were when it did not read, whether that was said)


def exchange_state(folder):
    """What tells one writing of the exchange's files from another."""
    try:
        with os.scandir(folder) as entries:
            return sorted((e.name, e.stat().st_size, e.stat().st_mtime_ns) for e in entries if e.is_file())
    except OSError:
        return []


def tell(text):
    """A line for work no operator started: Blender's console and, with a window, a box at the pointer."""
    print("JAGE Bridge: " + text)
    windows = bpy.context.window_manager.windows
    if bpy.app.background or not windows:
        return
    with bpy.context.temp_override(window=windows[0]):
        bpy.context.window_manager.popup_menu(lambda menu, _: menu.layout.label(text=text), title="JAGE Bridge", icon="ERROR")


def watch_exchanges():
    """A newer revision of an opened exchange (the editor sent the greybox again) re-imports it. One that does not read is looked at twice, as the
    editor may be writing it, then said once and left alone until its files change."""
    for c in list(bpy.data.collections):
        folder = mark(c, "exchange")
        if not folder or not os.path.isfile(os.path.join(folder, "bridge.json")):
            continue
        state = exchange_state(folder)
        earlier, said = damaged_exchanges.get(folder, (None, False))
        if said and earlier == state:
            continue
        try:
            if int(read_exchange(folder).get("revision", 1)) > int(mark(c, "revision") or 0):
                open_exchange(folder)
            damaged_exchanges.pop(folder, None)
        except (OSError, ValueError, TypeError, RuntimeError, struct.error, KeyError) as e:
            damaged_exchanges[folder] = (state, earlier == state)
            if earlier == state:
                tell("%s: a newer version of %s does not open; open the asset from JAGE again" % (e, c.name))
    return 1.0


def model_names(folder):
    """The names of the exchange's nodes, meshes and materials; empty sets when its model is gone."""
    try:
        model = read_exchange_model(folder)[2]
    except (OSError, ValueError, struct.error, RuntimeError, KeyError):
        model = {}
    return [{entry["name"] for entry in model.get(kind, []) if "name" in entry} for kind in ("nodes", "meshes", "materials")]


@contextlib.contextmanager
def names_of_model(collection):
    """Gives blocks Blender numbered on import (Cube.001 beside another Cube) the model's names for the time of an export: sub-asset ids follow the names."""
    objects = list(collection.all_objects)
    meshes = [ob.data for ob in objects if ob.type == "MESH"]
    materials = [mat for mesh in meshes for mat in mesh.materials if mat is not None]
    renamed = []
    for known, everything, blocks in zip(model_names(mark(collection, "exchange")), (bpy.data.objects, bpy.data.meshes, bpy.data.materials), (objects, meshes, materials)):
        own = {block.name for block in blocks}
        for block in blocks:
            numbered = block.name
            name = re.sub(r"\.\d{3,}$", "", numbered)
            if numbered in known or name not in known or name in own:
                continue
            holder = everything.get(name)
            if holder is not None:
                holder.name = "jage-send-back"
            block.name = name
            own.add(name)
            renamed.append((block, numbered, holder, name))
    try:
        yield
    finally:
        for block, numbered, holder, name in reversed(renamed):
            block.name = numbered
            if holder is not None:
                holder.name = name


def clips_of(model):
    """name -> (clips of that name, their channels)"""
    clips = {}
    for clip in model.get("animations", []):
        count, channels = clips.get(clip.get("name", ""), (0, 0))
        clips[clip.get("name", "")] = (count + 1, channels + len(clip.get("channels", [])))
    return clips


def lost_clips(folder, kept, names_only):
    """The clips the exchange could not carry, and those of it that `kept` lacks or, unless only names are known, holds with fewer channels."""
    info, _, model = read_exchange_model(folder)
    clips = clips_of(model)
    return set(info.get("lost_clips", [])) | {name for name, (count, channels) in clips.items() if kept.get(name, (0, 0))[0] < count or not names_only and kept[name][1] < channels}


def shapes_of(model):
    """name -> the shape names of a mesh"""
    return {mesh.get("name", "a mesh"): set(mesh.get("extras", {}).get("targetNames", [])) for mesh in model.get("meshes", [])}


def lost_shapes(folder, kept):
    """The meshes whose in-between shapes the exchange could not carry, and those of it that miss a shape in `kept`, None where it is not read."""
    info, _, model = read_exchange_model(folder)
    shapes = shapes_of(model)
    names = set(info.get("lost_shapes", [])) | {name for name, own in shapes.items() if kept is not None and own - kept.get(name, set())}
    return ["the morph shapes of " + name for name in sorted(names)]


def clips_on(data):
    """name -> (action, slot) of an animated block: one per action of its strips and the active one. An importer's track has the clip's name; on
    the tracks of Blender's stash and push down, and on one with several strips, the action has it, as in Blender's glTF exporter."""
    clips = {}
    if data is None:
        return clips
    for track in data.nla_tracks:
        strips = [strip for strip in track.strips if strip.action is not None]
        for strip in strips:
            own = len(strips) > 1 or track.name.startswith(("[Action Stash]", "NlaTrack"))
            if all(strip.action != action for action, _ in clips.values()):
                clips.setdefault(strip.action.name if own else track.name, (strip.action, getattr(strip, "action_slot", None)))
    if data.action is not None and all(data.action != action for action, _ in clips.values()):
        clips.setdefault(data.action.name, (data.action, getattr(data, "action_slot", None)))
    return clips


@contextlib.contextmanager
def fbx_takes(objects, stand):
    """Blender's FBX exporter plays one strip of one object per take, under the object's other tracks. For the time of an export a take is a clip:
    each object plays its action of that clip over the whole range and the others stand still, a bone at rest in what another clip keys. Yields the
    names of the takes written. `stand` is what scene_as_it_was yields: the exporter writes each object's own placement after the takes."""
    from io_scene_fbx import export_fbx_bin as exporter
    original, bake = getattr(exporter, "fbx_animations", None), getattr(exporter, "fbx_animations_do", None)
    if original is None or bake is None:
        raise RuntimeError("this Blender's FBX exporter cannot write the clips by their names; send back with Blender 4.5")
    clips, written = {}, set()
    for ob in objects:
        for name, clip in clips_on(ob.animation_data).items():
            clips.setdefault(name, {})[ob] = clip
    values = [(ob, path, REST.get(path.rpartition(".")[2], value) if path.startswith("pose.bones[") else value) for ob in objects for _, path, value in animated_values(ob)]
    values += [value for ob in objects for value in pose_of(ob, bones=False)]

    def takes(scene_data):
        animations, animated, first, last = [], set(), 1e100, -1e100
        for name, players in clips.items():
            for block, path, value in values:
                set_value(block, path, value)
            for ob in objects:
                if ob.animation_data is not None:
                    action, slot = players.get(ob, (None, None))
                    ob.animation_data.use_nla = False
                    ob.animation_data.action = action
                    if slot is not None:
                        ob.animation_data.action_slot = slot
            ranges = [action.frame_range for action, _ in players.values()]
            player, (action, _) = next(iter(players.items()))
            start, length = min(r[0] for r in ranges), max(r[1] for r in ranges) - min(r[0] for r in ranges)
            step = length / math.ceil(length - 1e-3) if length > 1e-3 else 1.0  # the last sample is the clip's end, between two frames too
            settings = scene_data.settings._replace(bake_anim_step=step)
            take = bake(scene_data._replace(settings=settings), (player, action), start, start + length + step / 1000, True, force_keep=True)
            if take is None:
                continue
            stack, curves, layer, *_ = take
            animations.append((stack, curves, layer, name.encode(), 0.0, length))
            animated |= {(key, prop) for key, (_, nodes) in curves.items() for prop in nodes}
            first, last = 0.0, max(last, length)
            written.add(name)
        stand()
        return animations, animated, first, last

    exporter.fbx_animations = takes
    try:
        yield written
    finally:
        exporter.fbx_animations = original


@contextlib.contextmanager
def fbx_image_paths(project, folder):
    """Blender's FBX exporter writes each image's absolute path; for the time of an export it writes one relative to `folder`, or the
    file name alone for an image outside the project, whose path would name the sender's folders. An image that lies in the .blend file
    only, as every image of an exchange does, goes into the FBX by its name; the exporter would name a file there is none of."""
    from io_scene_fbx import export_fbx_bin as exporter
    absolute, element = (getattr(exporter, name, None) for name in ("_gen_vid_path", "fbx_data_video_elements"))
    if absolute is None or element is None:
        raise RuntimeError("this Blender's FBX exporter would write the absolute paths of the images; send back with Blender 4.5")
    project = os.path.normpath(project)

    def packed_only(image):
        return image.packed_file is not None and not (image.filepath and os.path.isfile(bpy.path.abspath(image.filepath, library=image.library)))

    def with_content(root, image, scene_data):
        if packed_only(image):
            settings = scene_data.settings
            scene_data = scene_data._replace(settings=settings._replace(media_settings=settings.media_settings._replace(embed_textures=True)))
        return element(root, image, scene_data)

    def relative(image, scene_data):
        if packed_only(image):
            return (re.sub(r"[\\/:]", "_", image.name),) * 2
        path, written = absolute(image, scene_data)
        if written not in ("", "."):
            try:
                inside = os.path.commonpath([project, path]) == project
            except ValueError:  # another drive
                inside = False
            written = os.path.relpath(path, folder).replace(os.sep, "/") if inside else os.path.basename(path)
        return written, written

    exporter._gen_vid_path, exporter.fbx_data_video_elements = relative, with_content
    try:
        yield
    finally:
        exporter._gen_vid_path, exporter.fbx_data_video_elements = absolute, element


@contextlib.contextmanager
def fbx_base_colours(objects):
    """Blender's FBX exporter sees an image only where it is linked to the base colour itself, and writes the colour below that link, which
    nobody sees in Blender. For the time of an export the tint the glTF importer multiplies in is that colour, and white where there is none."""
    was = []
    for material in {slot.material for ob in objects for slot in ob.material_slots if slot.material and slot.material.node_tree and not slot.material.library}:
        links = material.node_tree.links
        for colour in [node.inputs["Base Color"] for node in material.node_tree.nodes if node.type == "BSDF_PRINCIPLED"]:
            if not colour.links:
                continue
            shown = source = colour.links[0].from_socket
            tint, node = (1, 1, 1, 1), source.node
            if node.type == "MIX" and node.data_type == "RGBA" and node.blend_type == "MULTIPLY" and not node.inputs[0].links and node.inputs[0].default_value == 1:
                pair = sorted((s for s in node.inputs if s.identifier in ("A_Color", "B_Color")), key=lambda s: not s.links)
                if pair[0].links and not pair[1].links:
                    source, tint = pair[0].links[0].from_socket, tuple(pair[1].default_value)
            if source.node.type == "TEX_IMAGE":
                was.append((links, colour, shown, tuple(colour.default_value)))
                links.new(source, colour)
                colour.default_value = tint
    try:
        yield
    finally:
        for links, colour, shown, value in was:
            links.new(shown, colour)
            colour.default_value = value


@contextlib.contextmanager
def fbx_axes_in_vertices():
    """Blender's FBX exporter turns the root objects from Z up to Y up, which the import leaves as a rotation of theirs, so every round trip
    would add one. With bake_space_transform it turns meshes and empties as the glTF importer did, vertices included; for the time of an
    export it turns an armature the same way."""
    from io_scene_fbx.fbx_utils import ObjectWrapper
    own = ObjectWrapper.__dict__.get("use_bake_space_transform")
    if own is None:
        raise RuntimeError("this Blender's FBX exporter would turn the nodes; send back with Blender 4.5")

    def turned(wrapper, scene_data):
        return own(wrapper, scene_data) or scene_data.settings.bake_space_transform and wrapper._tag in {"OB", "DP"} and wrapper.bdata.type == "ARMATURE"

    ObjectWrapper.use_bake_space_transform = turned
    try:
        yield
    finally:
        ObjectWrapper.use_bake_space_transform = own


def send_back(collection, losses=None):
    """Writes the collection over its JAGE asset; returns the written path. What the asset would lose is an error that names it, and so is an exchange
    too damaged to tell; with allow_loss set the file is written all the same and `losses` takes both."""
    target = os.path.join(mark(collection, "project"), mark(collection, "target"))
    objects = [ob for ob in collection.all_objects]
    if not objects:
        raise RuntimeError("the collection is empty")
    ext = os.path.splitext(target)[1].lower()
    if ext not in (".glb", ".gltf", ".fbx"):
        raise RuntimeError("%s cannot be sent back: the add-on writes .glb, .gltf and .fbx" % os.path.basename(target))
    os.makedirs(os.path.dirname(target), exist_ok=True)
    with staging_folder(mark(collection, "project")) as staging:
        staged = os.path.join(staging, os.path.basename(target))
        with names_of_model(collection), scene_as_it_was(objects) as stand:
            if ext == ".fbx":
                with fbx_image_paths(mark(collection, "project"), os.path.dirname(target)), fbx_axes_in_vertices(), \
                        fbx_base_colours(objects), fbx_takes(objects, stand) as written:
                    bpy.ops.export_scene.fbx(filepath=staged, use_selection=True, apply_scale_options="FBX_SCALE_UNITS", axis_forward="-Z", axis_up="Y",
                                             bake_space_transform=True, add_leaf_bones=False, bake_anim_simplify_factor=0.0)
                # a take plays the objects' tracks, not those of their shape keys
                lost = {name for ob in objects if ob.type == "MESH" and ob.data.shape_keys for name in clips_on(ob.data.shape_keys.animation_data)}
                kept, shapes = {name: (1, 0) for name in written}, None
            else:
                # Blender drops shape keys where it applies modifiers; a skin's armature needs no applying
                apply = any(modifier.type != "ARMATURE" for ob in objects for modifier in ob.modifiers)
                export_gltf(staged, dict(SEND_BACK_PROFILE, export_format="GLTF_SEPARATE" if ext == ".gltf" else "GLB", export_apply=apply))
                model = read_gltf(staged)[0]
                lost, kept, shapes = set(), clips_of(model), shapes_of(model)
        names, why = sorted(lost), ""
        try:
            exchange = mark(collection, "exchange")
            names = sorted(lost | lost_clips(exchange, kept, ext == ".fbx")) + lost_shapes(exchange, shapes)
        except Damaged as e:
            why = str(e)
        if (names or why) and not bpy.context.scene.jage.allow_loss:
            would = ["it would lose " + ", ".join(names)] * bool(names) + ["what it would lose is not known in full, since " + why] * bool(why)
            raise RuntimeError("%s keeps its file: %s; turn on Send back with losses to replace it with your edits" % (os.path.basename(target), "; ".join(would)))
        if losses is not None:
            losses[:] = ["lost " + ", ".join(names)] * bool(names) + ["what was lost is not known in full, since " + why] * bool(why)
        move_files(staging, os.path.dirname(target))
        bpy.context.scene.jage.allow_loss = False
    return target


class JAGE_OT_open_from_jage(bpy.types.Operator):
    bl_idname = "jage.open_from_jage"
    bl_label = "Open from JAGE"
    bl_description = "Import a JAGE exchange folder (written by the editor's Open in Blender) into its own collection"
    directory: StringProperty(subtype="DIR_PATH")

    def execute(self, context):
        try:
            c = open_exchange(bpy.path.abspath(self.directory))
        except Damaged as e:
            self.report({"ERROR"}, "%s: open the asset from JAGE again" % e)
            return {"CANCELLED"}
        except (OSError, RuntimeError, ValueError, KeyError, struct.error) as e:
            self.report({"ERROR"}, str(e))
            return {"CANCELLED"}
        finally:
            report_unrestored(self)
        self.report({"INFO"}, "opened %s" % c.name)
        return {"FINISHED"}

    def invoke(self, context, event):
        context.window_manager.fileselect_add(self)
        return {"RUNNING_MODAL"}


class JAGE_OT_send_back(bpy.types.Operator):
    bl_idname = "jage.send_back"
    bl_label = "Send back to JAGE"
    bl_description = "Write the active JAGE collection over the asset it came from: same file, same asset id, scene references stay"

    def execute(self, context):
        collection = context.collection
        if collection is None or not mark(collection, "target"):
            self.report({"ERROR"}, "the active collection did not come from JAGE (Open from JAGE)")
            return {"CANCELLED"}
        dropped = []
        try:
            path = send_back(collection, losses=dropped)
        except (AttributeError, OSError, RuntimeError, ValueError, struct.error, KeyError) as e:
            self.report({"ERROR"}, str(e))
            return {"CANCELLED"}
        finally:
            report_unrestored(self)
        if dropped:
            self.report({"WARNING"}, "sent back %s (%s)" % (path, "; ".join(dropped)))
        else:
            self.report({"INFO"}, "sent back %s" % path)
        return {"FINISHED"}


class JAGE_PT_panel(bpy.types.Panel):
    bl_label = "JAGE"
    bl_space_type = "VIEW_3D"
    bl_region_type = "UI"
    bl_category = "JAGE"

    def draw(self, context):
        s = context.scene.jage
        col = self.layout.column()
        col.prop(s, "project_root")
        col.prop(s, "subfolder")
        col.prop(s, "size_class")
        col.prop(s, "check_scale")
        col.prop(s, "check_unapplied")
        col.prop(s, "check_rig")
        col.prop(s, "jage_executable")
        if s.rig_status:
            col.label(text=s.rig_status, icon="CHECKMARK" if s.rig_ok else "ERROR")
        col.separator()
        col.operator("jage.send_selection", icon="EXPORT")
        col.operator("jage.send_collection", icon="OUTLINER_COLLECTION")
        col.separator()
        col.prop(s, "reference_height")
        col.operator("jage.reference_figure", icon="ARMATURE_DATA")
        col.operator("jage.check", icon="CHECKMARK")
        col.separator()
        col.operator("jage.open_from_jage", icon="IMPORT")
        col.operator("jage.send_back", icon="FILE_REFRESH")
        col.prop(s, "allow_loss")


CLASSES = (JageSettings, JAGE_OT_send_selection, JAGE_OT_send_collection, JAGE_OT_reference_figure, JAGE_OT_check, JAGE_OT_open_from_jage, JAGE_OT_send_back, JAGE_PT_panel)


def register():
    for c in CLASSES:
        bpy.utils.register_class(c)
    bpy.types.Scene.jage = bpy.props.PointerProperty(type=JageSettings)


def unregister():
    del bpy.types.Scene.jage
    for c in reversed(CLASSES):
        bpy.utils.unregister_class(c)


if __name__ == "__main__":
    register()
