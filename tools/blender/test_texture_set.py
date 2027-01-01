#!/usr/bin/env python3
"""A painted cube becomes a texture set without a window, and the engine shows it on the cube (manual 10, "Textures from Blender").

Blender makes the cube, `jage textureset script --tool blender` writes the script, Blender bakes with it, and `jage textureset import` puts the
set on the cube in a scene. The model the scene holds is grey, so a colour in the picture comes from the set.
Usage: test_texture_set.py <jage executable> <blender executable>; without a Blender it says so and ends with 77 (ctest: Skipped)."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

RED, GREEN = (204, 26, 26), (26, 204, 26)


def make(work):
    """Inside Blender: Crate.glb with a grey material, then crate.blend with the same cube painted, red in the lower half of its picture."""
    import bpy
    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.mesh.primitive_cube_add(size=1.0)
    cube = bpy.context.object
    cube.name = "Crate"
    material = bpy.data.materials.new("Wood")
    material.use_nodes = True
    cube.data.materials.append(material)
    bpy.ops.export_scene.gltf(filepath=os.path.join(work, "Crate.glb"), export_format="GLB")
    tree = material.node_tree
    shader = next(node for node in tree.nodes if node.bl_idname == "ShaderNodeBsdfPrincipled")
    output = next(node for node in tree.nodes if node.bl_idname == "ShaderNodeOutputMaterial")
    paint = bpy.data.images.new("Paint", 64, 64)
    paint.pixels = [c for colour in (RED, GREEN) for c in [x / 255 for x in (*colour, 255)] * (64 * 32)]
    paint.pack()
    picture, height = tree.nodes.new("ShaderNodeTexImage"), tree.nodes.new("ShaderNodeDisplacement")
    picture.image = paint
    picture.interpolation = "Closest"
    tree.links.new(picture.outputs["Color"], shader.inputs["Base Color"])
    shader.inputs["Metallic"].default_value = 0.25
    shader.inputs["Roughness"].default_value = 0.2
    height.inputs["Height"].default_value = 0.75
    tree.links.new(height.outputs["Displacement"], output.inputs["Displacement"])
    bpy.ops.wm.save_as_mainfile(filepath=os.path.join(work, "crate.blend"))


def main():
    jage, blender = os.path.abspath(sys.argv[1]), sys.argv[2]
    if not os.path.isfile(blender):
        print("no Blender on the PATH: the baked set of a painted cube is not checked")
        sys.exit(77)
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "ci"))
    from graphics_device import no_device, skip_without_device
    from png_pixels import read_png_rgba
    from test_temp import temp_dir

    def run(*args, code=0):
        done = subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace")
        assert code is None or done.returncode == code, f"{' '.join(args)}: exit {done.returncode}\n{done.stdout[-3000:]}{done.stderr[-3000:]}"
        return done.stdout + done.stderr

    def edit(command, *pairs):
        out = run(jage, "edit", command, "--project", project, "--scene", "main", *pairs)
        return json.loads(out[out.index("{"):out.rindex("}") + 1])

    with temp_dir("blender-texture-set") as root:
        work, project = str(root), os.path.join(str(root), "game")
        start = (blender, "--background", "--factory-startup")
        run(*start, "--python-exit-code", "1", "--python", os.path.abspath(__file__), "--", "make", work)
        run(jage, "scene", "project-create", project, "Game")
        props = os.path.join(project, "assets", "props")
        os.makedirs(props)
        script = os.path.join(work, "jage_bake.py")
        Path(script).write_text(subprocess.run([jage, "textureset", "script", "--tool", "blender", "--project", project, "--folder", "props"],
                                               check=True, capture_output=True, text=True, encoding="utf-8").stdout, encoding="utf-8")
        before = Path(work, "crate.blend").read_bytes()
        said = run(*start, os.path.join(work, "crate.blend"), "--python-exit-code", "1", "--python", script, "--", "--samples", "16", "Crate")
        assert sorted(os.listdir(props)) == ["Wood_BaseColor.png", "Wood_Mask.png", "Wood_Normal_OpenGL.png"], said[-3000:]
        assert Path(work, "crate.blend").read_bytes() == before, "the bake changed the Blender file"

        def texel(name, u, v):
            width, height, pixels = read_png_rgba(os.path.join(props, name))
            assert (width, height) == (64, 64), (name, width, height)
            at = 4 * (int((1 - v) * height) * width + int(u * width))
            return list(pixels[at:at + 4])

        # the faces of Blender's own cube fill the middle column of its UV map from the lower edge to the upper one
        for name, v, wanted in (("Wood_BaseColor.png", 0.2, (*RED, 255)), ("Wood_BaseColor.png", 0.8, (*GREEN, 255)), ("Wood_Normal_OpenGL.png", 0.2, (128, 128, 255, 255)),
                                ("Wood_Mask.png", 0.2, (64, 255, 191, 204))):  # metallic, occlusion, height, smoothness
            found = texel(name, 0.5, v)
            assert all(abs(a - b) <= 2 for a, b in zip(found, wanted)), (name, v, found, wanted)

        shutil.copy(os.path.join(work, "Crate.glb"), props)
        run(jage, "assets", "scan", "--project", project)
        cube = edit("model.place", "path=props/Crate.glb")["created"]
        camera = edit("entity.create", "name=Camera")["created"]
        edit("component.add", "id=" + camera, "type=Camera")
        edit("component.add", "id=" + camera, "type=Transform", 'value={"position": [0.0, 0.0, 2.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]}')
        edit("component.add", "id=" + edit("entity.create", "name=Sun")["created"], "type=Light", 'value={"$v": 2, "kind": "Directional", "intensity": 400.0}')
        out = run(jage, "textureset", "import", "--project", project, "--scene", "main", "--on", cube, "--tool", "Blender", *["assets/props/" + n for n in
                  ("Wood_BaseColor.png", "Wood_Mask.png", "Wood_Normal_OpenGL.png")])
        made = json.loads(out[out.index("{"):out.rindex("}") + 1])["sets"]
        assert len(made) == 1 and made[0]["slots"] and not made[0]["questions"], made
        shot = os.path.join(work, "shot.png")
        out = run(jage, "render", project, "main", "--out", shot, "--size", "64x64", code=None)
        if not os.path.isfile(shot) and ("no native backend" in out or no_device(out)):
            skip_without_device("the set on the cube in the engine's picture", out)
        width, height, pixels = read_png_rgba(shot)
        centre = list(pixels[4 * (height // 2 * width + width // 2):][:3])
        assert max(centre) - min(centre) > 40, f"the cube in the picture has no colour: {centre}\n{out[-2000:]}"
    print("blender-texture-set-ok")


if __name__ == "__main__":
    if "make" in sys.argv:
        make(sys.argv[sys.argv.index("make") + 1])
    else:
        main()
