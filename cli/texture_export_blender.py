#!/usr/bin/env python3
"""The script `jage textureset script --tool blender` prints, run against a stand-in of Blender's Python interface.

The stand-in has the nodes, sockets, pictures and arguments under the names of Blender's public API reference and refuses every other one. Its
bake reads the node tree, so a file holds what the script put on the surface. tools.blender_texture_set runs the script in Blender itself.
Usage: texture_export_blender.py <jage executable>"""
import array
import contextlib
import io
import os
from pathlib import Path
import sys
import types

sys.path.insert(0, str(Path(__file__).resolve().parent))
from texture_export import answer, jage, png, temp_dir  # noqa: E402

AXES = {sign + axis for sign in ("POS_", "NEG_") for axis in "XYZ"}
# the arguments of bpy.ops.object.bake; the ones without a list of values take any
BAKE = {"type": {"COMBINED", "AO", "SHADOW", "POSITION", "NORMAL", "UV", "ROUGHNESS", "EMIT", "ENVIRONMENT", "DIFFUSE", "GLOSSY", "TRANSMISSION"}, "pass_filter": None,
        "filepath": None, "width": None, "height": None, "margin": None, "margin_type": {"ADJACENT_FACES", "EXTEND"}, "use_selected_to_active": None,
        "max_ray_distance": None, "cage_extrusion": None, "cage_object": None, "normal_space": {"OBJECT", "TANGENT"}, "normal_r": AXES, "normal_g": AXES,
        "normal_b": AXES, "target": {"IMAGE_TEXTURES", "VERTEX_COLORS"}, "save_mode": {"INTERNAL", "EXTERNAL"}, "use_clear": None, "use_cage": None,
        "use_split_materials": None, "use_automatic_name": None, "uv_layer": None}
WHITE = (1.0, 1.0, 1.0, 1.0)
# the inputs and outputs of each node: name, type, value
NODES = {
    "ShaderNodeBsdfPrincipled": ([("Base Color", "RGBA", (0.8, 0.8, 0.8, 1.0)), ("Metallic", "VALUE", 0.0), ("Roughness", "VALUE", 0.5), ("Alpha", "VALUE", 1.0),
                                  ("Emission Color", "RGBA", WHITE), ("Emission Strength", "VALUE", 0.0)], [("BSDF", "SHADER", None)]),
    "ShaderNodeBsdfGlass": ([("Color", "RGBA", WHITE)], [("BSDF", "SHADER", None)]),
    "ShaderNodeMixShader": ([("Fac", "VALUE", 0.5), ("Shader", "SHADER", None), ("Shader", "SHADER", None)], [("Shader", "SHADER", None)]),
    "ShaderNodeEmission": ([("Color", "RGBA", WHITE), ("Strength", "VALUE", 1.0)], [("Emission", "SHADER", None)]),
    "ShaderNodeMath": ([("Value", "VALUE", 0.5)] * 3, [("Value", "VALUE", None)]),
    "ShaderNodeDisplacement": ([("Height", "VALUE", 0.0), ("Midlevel", "VALUE", 0.5), ("Scale", "VALUE", 1.0)], [("Displacement", "VECTOR", None)]),
    "ShaderNodeOutputMaterial": ([("Surface", "SHADER", None), ("Volume", "SHADER", None), ("Displacement", "VECTOR", None)], []),
    "ShaderNodeTexImage": ([("Vector", "VECTOR", None)], [("Color", "RGBA", None), ("Alpha", "VALUE", None)]),
}


class Named(list):
    """A collection that is read by place or by name."""
    def __getitem__(self, key):
        if not isinstance(key, str):
            return super().__getitem__(key)
        found = [x for x in self if x.name == key]
        if not found:
            raise KeyError(key)
        return found[0]

    def __contains__(self, key):
        return any(x.name == key for x in self) if isinstance(key, str) else any(x is key for x in self)


class Socket:
    __slots__ = ("node", "name", "type", "default_value", "links", "out")

    def __init__(self, node, name, kind, value, out):
        self.node, self.name, self.type, self.default_value, self.links, self.out = node, name, kind, value, [], out

    @property
    def is_linked(self):
        return bool(self.links)


class Link:
    __slots__ = ("from_socket", "to_socket")

    def __init__(self, start, end):
        self.from_socket, self.to_socket = start, end

    @property
    def from_node(self):
        return self.from_socket.node


class Node:
    __slots__ = ("bl_idname", "name", "inputs", "outputs", "image", "operation")

    def __init__(self, kind):
        self.bl_idname = self.name = kind
        self.inputs, self.outputs = (Named(Socket(self, *socket, out) for socket in part) for part, out in zip(NODES[kind], (False, True)))
        self.image, self.operation = None, "ADD"


class Nodes(Named):
    active = None

    def new(self, kind):
        self.append(Node(kind))
        return self[-1]


class Links:
    __slots__ = ()

    def new(self, start, end):
        if not start.out or end.out or (start.type == "SHADER") != (end.type == "SHADER"):
            raise ValueError(f"no link from {start.name} to {end.name}")
        for old in list(end.links):
            self.remove(old)
        link = Link(start, end)
        start.links.append(link)
        end.links.append(link)

    def remove(self, link):
        link.from_socket.links.remove(link)
        link.to_socket.links.remove(link)


class Tree:
    def __init__(self):
        self.nodes, self.links = Nodes(), Links()

    def get_output_node(self, target):
        assert target in ("ALL", "EEVEE", "CYCLES"), target
        return next((node for node in self.nodes if node.bl_idname == "ShaderNodeOutputMaterial"), None)


class Material:
    __slots__ = ("name", "node_tree")

    def __init__(self, name):
        self.name, self.node_tree = name, Tree()

    def node(self, kind, to=None, **values):
        """A node with these inputs, its first output linked to `to`."""
        made = self.node_tree.nodes.new(kind)
        for name, value in values.items():
            made.inputs[name.replace("_", " ")].default_value = value
        if to is not None:
            self.node_tree.links.new(made.outputs[0], to)
        return made


class Values:
    """A property array: what foreach_get and foreach_set see of it."""
    def __init__(self, values):
        self.values = values

    def foreach_get(self, *args):
        assert len(args[-1]) == len(self.values) and args[:-1] in ((), ("vector",)), args[:-1]
        args[-1][:] = array.array("f", self.values)

    def foreach_set(self, *args):
        assert len(args[-1]) == len(self.values) and args[:-1] in ((), ("vector",)), args[:-1]
        self.values = list(args[-1])


class Image:
    __slots__ = ("name", "size", "alpha", "is_data", "pixels", "filepath_raw", "file_format")
    written = {}

    def __init__(self, name, width, height, *, alpha=False, float_buffer=False, stereo3d=False, is_data=False, tiled=False):
        self.name, self.size, self.alpha, self.is_data, self.filepath_raw, self.file_format = name, (width, height), alpha, is_data, "", "TARGA"
        self.pixels = Values([0.0] * (4 * width * height))

    def fill(self, rgb, rgb_is_data):
        """A bake writes linear values, and a colour picture keeps them as sRGB bytes."""
        if not rgb_is_data and not self.is_data:
            rgb = [12.92 * c if c <= 0.0031308 else 1.055 * c ** (1 / 2.4) - 0.055 for c in rgb]
        self.pixels.values = [int(min(max(c, 0.0), 1.0) * 255 + 0.5) / 255 for c in (*rgb, 1.0)] * (self.size[0] * self.size[1])

    def save(self):
        assert self.file_format == "PNG", self.file_format
        texels = {tuple(self.pixels.values[i:i + 4]) for i in range(0, len(self.pixels.values), 4)}
        assert len(texels) == 1, f"{self.filepath_raw}: {len(texels)} values"
        texel = [round(c * 255) for c in texels.pop()][:4 if self.alpha else 3]
        self.written[os.path.basename(self.filepath_raw)] = (texel, self.size)
        Path(self.filepath_raw).write_bytes(png(texel))


class UvMap:
    def __init__(self, name, corners):
        self.name, self.uv, self.active_render = name, Values(corners), True


class UvMaps(Named):
    def new(self, *, name="UVMap", do_init=True):
        self.append(UvMap(name, [0.0] * len(self[0].uv.values)))
        return self[-1]

    @property
    def active_render(self):
        return self[0] if self else None


class Thing:
    """A mesh object whose faces are squares: for each the material and the corner of its square in the UV map."""
    def __init__(self, name, faces, side=1.0):
        self.name, self.type, self.mode, self.hide_render, self.selected = name, "MESH", "OBJECT", False, False
        materials = list(dict.fromkeys(material for material, _ in faces))
        self.material_slots = [types.SimpleNamespace(material=material) for material in materials]
        corners = [at + by * side for _, (u, v) in faces for du, dv in ((0, 0), (1, 0), (1, 1), (0, 1)) for at, by in ((u, du), (v, dv))]
        polygons = [types.SimpleNamespace(loop_start=4 * i, loop_total=4, material_index=materials.index(m)) for i, (m, _) in enumerate(faces)]
        self.data = types.SimpleNamespace(polygons=polygons, loops=range(4 * len(faces)), uv_layers=UvMaps([UvMap("UVMap", corners)]), update=lambda: None)

    def visible_get(self):
        return True

    def select_set(self, state):
        self.selected = state


def value(socket):
    """What an input gets or an output gives, as red, green and blue."""
    if not socket.out:
        if socket.links:
            return value(socket.links[0].from_socket)
        given = socket.default_value
        return tuple(given[:3]) if isinstance(given, tuple) else (given,) * 3
    node = socket.node
    if node.bl_idname == "ShaderNodeTexImage":
        return tuple(node.image.pixels.values[:3])
    assert node.bl_idname == "ShaderNodeMath" and node.operation in ("ADD", "SUBTRACT"), node.bl_idname
    a, b = (sum(value(node.inputs[i])) / 3 for i in (0, 1))
    return (a - b if node.operation == "SUBTRACT" else a + b,) * 3


def glow(socket, kind):
    """What an EMIT bake sees of a surface; any other bake needs the material itself there."""
    node = socket.links[0].from_node
    if node.bl_idname == "ShaderNodeMixShader":
        a, b = glow(node.inputs[1], kind), glow(node.inputs[2], kind)
        return [x + (y - x) * value(node.inputs[0])[0] for x, y in zip(a, b)]
    assert node.bl_idname == ("ShaderNodeEmission" if kind == "EMIT" else "ShaderNodeBsdfPrincipled"), f"a bake {kind} of {node.bl_idname}"
    return [c * value(node.inputs["Strength"])[0] for c in value(node.inputs["Color"])] if kind == "EMIT" else {"AO": (0.4,) * 3, "NORMAL": (0.5, 0.5, 1.0)}[kind]


def install(things):
    """Puts the stand-in where the script imports it; returns its bpy and the bakes it is asked for."""
    bakes, view = [], types.SimpleNamespace(objects=type("Objects", (Named,), {"active": None})(things))

    def bake(**given):
        for name, wanted in given.items():
            if name not in BAKE or (BAKE[name] is not None and wanted not in BAKE[name]):
                raise TypeError(f"bake: no {name}={wanted}")
        ob = view.objects.active
        assert [x for x in view.objects if x.selected] == [ob] and bpy.context.scene.render.engine == "CYCLES"
        bakes.append((ob.name, given["type"], given["margin"], given["uv_layer"]))
        uvs = ob.data.uv_layers[given["uv_layer"]].uv.values
        for face in ob.data.polygons:
            tree = ob.material_slots[face.material_index].material.node_tree
            assert tree.nodes.active.bl_idname == "ShaderNodeTexImage" and not tree.nodes.active.outputs[0].links, "a picture to bake into"
            corners = uvs[2 * face.loop_start:2 * (face.loop_start + face.loop_total)]
            if min(corners) >= 0.0 and max(corners) <= 1.0:
                tree.nodes.active.image.fill(glow(tree.get_output_node("CYCLES").inputs["Surface"], given["type"]), given["type"] != "EMIT")
        return {"FINISHED"}

    bpy = types.ModuleType("bpy")
    scene = types.SimpleNamespace(render=types.SimpleNamespace(engine="BLENDER_EEVEE"), cycles=types.SimpleNamespace(samples=0, use_denoising=True))
    bpy.app = types.SimpleNamespace(background=True, version=(5, 2, 0))
    bpy.context = types.SimpleNamespace(scene=scene, view_layer=view, object=None)
    bpy.data = types.SimpleNamespace(images=types.SimpleNamespace(new=Image, remove=lambda image: None))
    bpy.ops = types.SimpleNamespace(object=types.SimpleNamespace(bake=bake))
    sys.modules["bpy"] = bpy
    return bpy, bakes


def run(script, *args):
    """The script as Blender starts it; returns its exit code and what it said."""
    said = io.StringIO()
    sys.argv = ["blender", "--background", "crate.blend", "--python", "jage_bake.py", "--", *args]
    with contextlib.redirect_stdout(said), contextlib.redirect_stderr(said):
        try:
            exec(compile(script, "jage_bake.py", "exec"), {"__name__": "__main__"})
            code = 0
        except SystemExit as e:
            code = e.code
    return code, said.getvalue()


def painted():
    """Paint: a painted colour, a roughness picture and a height. Lamp: two shaders mixed, one that glows and one that is half clear."""
    paint, lamp = Material("Paint"), Material("Lamp")
    end = paint.node("ShaderNodeOutputMaterial")
    shader = paint.node("ShaderNodeBsdfPrincipled", end.inputs["Surface"], Metallic=0.25)
    lamp.node("ShaderNodeTexImage").image = Image("Glass", 16, 16)
    for name, texel in (("Base Color", (0.25, 1.0, 0.0)), ("Roughness", (0.2, 0.2, 0.2))):
        source = paint.node("ShaderNodeTexImage", shader.inputs[name])
        source.image = Image(name, 8, 4)
        source.image.pixels.values = [*texel, 1.0] * 32
    paint.node("ShaderNodeDisplacement", end.inputs["Displacement"], Height=0.75)
    mix = lamp.node("ShaderNodeMixShader", lamp.node("ShaderNodeOutputMaterial").inputs["Surface"])
    lamp.node("ShaderNodeBsdfPrincipled", mix.inputs[1], Base_Color=(1.0, 0.0, 0.0, 1.0), Emission_Color=(1.0, 0.5, 0.0, 1.0), Emission_Strength=5.0)
    lamp.node("ShaderNodeBsdfPrincipled", mix.inputs[2], Base_Color=(0.0, 0.0, 1.0, 1.0), Metallic=0.5, Roughness=0.0, Alpha=0.5)
    return paint, lamp


def main():
    with temp_dir("texture-export-blender") as root:
        project = os.path.join(str(root), "game")
        jage("scene", "project-create", project, "Game")
        folder = os.path.join(project, "assets", "props")
        os.makedirs(folder)
        script = jage("textureset", "script", "--tool", "blender", "--project", project, "--folder", "props")
        paint, lamp = painted()
        things = [Thing("Crate", [(paint, (0, 0)), (lamp, (0, 0))]), Thing("Lid", [(paint, (0, 0))]), Thing("Pipe", [(lamp, (1, 0))]), Thing("Left out", [(Material("Plain"), (0, 0))])]
        bpy, bakes = install(things)
        code, said = run(script, "Crate", "Lid", "Pipe")
        assert code == 0 and "13 files" in said and "Lamp glows with a strength of 5" in said, said
        written = {name: texel for name, (texel, _) in Image.written.items()}
        assert sorted(written) == sorted(os.listdir(folder)) and len(written) == 13, sorted(written)
        assert written["Paint_Mask.png"] == [64, 102, 191, 204], written["Paint_Mask.png"]  # metallic, occlusion, height, smoothness
        assert written["Paint_BaseColor.png"] == [137, 255, 0] and written["Paint_Normal_OpenGL.png"] == [128, 128, 255], written
        assert Image.written["Paint_Mask.png"][1] == (8, 4) and Image.written["Lamp_Mask.1001.png"][1] == (16, 16), Image.written  # as large as their pictures
        for tile in (".1001.png", ".1002.png"):
            assert written["Lamp_Mask" + tile] == [64, 102, 128, 191] and written["Lamp_Opacity" + tile] == [191] * 3, written
            assert written["Lamp_Emissive" + tile] == [188, 137, 0] and written["Lamp_BaseColor" + tile] == [188, 0, 188], written
        # Paint lies on two objects: the last round of both has no margin that could cover the other one
        rounds = [(name, margin) for name, kind, margin, _ in bakes if kind == "AO" and name in ("Crate", "Lid")]
        assert rounds[:4] == [("Crate", 4), ("Lid", 4), ("Crate", 0), ("Lid", 0)] and ("Pipe", "AO", 4, "JAGE tile") in bakes, bakes

        made = answer(jage("textureset", "import", "--project", project, *["assets/props/" + name for name in sorted(written)]))
        assert len(made["sets"]) == 3 and not any(s["questions"] for s in made["sets"]), made

        # what cannot be baked is named, and no file is written
        before = sorted(os.listdir(folder))
        glass = Material("Window")
        glass.node("ShaderNodeBsdfGlass", glass.node("ShaderNodeOutputMaterial").inputs["Surface"])
        for thing, why in ((Thing("Pane", [(glass, (0, 0))]), "ShaderNodeBsdfGlass"), (Thing("Wall", [(painted()[0], (0, 0))], side=3.0), "repeats")):
            install([thing])
            code, said = run(script)
            assert code == 1 and why in said and sorted(os.listdir(folder)) == before, said
    print("texture-export-blender-ok")


if __name__ == "__main__":
    main()
