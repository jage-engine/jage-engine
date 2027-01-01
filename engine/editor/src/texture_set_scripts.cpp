// What makes another program write JAGE's maps: a script or a command line to start there, and the table for its export window.
// Scripts and tables are written from one list, kOwnMaps (manual 10, "Textures from other programs").
#include <span>
#include <string>
#include <string_view>

#include "jage/assets/assets.hpp"
#include "jage/assets/texture_names.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/texture_sets.hpp"
#include "jage/platform/file.hpp"

namespace jage::editor {
namespace {
using assets::TextureMap;
using core::json::Array;
using core::json::Value;
using enum TextureMap;

// The files of a set as JAGE reads them without a question; `optional`: only where the material has it.
struct OwnMap {
    std::string_view ending;
    TextureMap map;
    bool optional = false;
};
constexpr OwnMap kOwnMaps[] = {{"_BaseColor", Color, true}, {"_Normal_OpenGL", Normal}, {"_Mask", Packed}, {"_Emissive", Emissive, true}, {"_Opacity", Opacity, true}};
constexpr std::string_view kChannelNames[] = {"red", "green", "blue", "alpha"};

// Where a program keeps what one of our channels holds: the kind and the name its script goes by, and the words its user reads.
struct ToolMap {
    TextureMap map;
    std::string_view kind, name, label;
};
using ToolMaps = std::span<const ToolMap>;
// source: the maker's public Python manual, page "export module", and its export window
constexpr ToolMap kPainterMaps[] = {
    {Color, "documentMap", "baseColor", "Base Color"}, {Normal, "virtualMap", "Normal_OpenGL", "Normal OpenGL"}, {Metallic, "documentMap", "metallic", "Metallic"},
    {Occlusion, "virtualMap", "AO_Mixed", "Mixed AO"}, {Height, "documentMap", "height", "Height"},              {Smoothness, "virtualMap", "Glossiness", "Glossiness"},
    {Emissive, "documentMap", "emissive", "Emissive"}, {Opacity, "documentMap", "opacity", "Opacity"}};
// source: Blender's public manual, pages "Principled BSDF", "Displacement" and "Render Baking"; the kinds are those of kBlenderScript
constexpr ToolMap kBlenderMaps[] = {
    {Color, "color", "Base Color", "Base Color"}, {Normal, "bake", "NORMAL", "bake type Normal, space Tangent, +X +Y +Z"}, {Metallic, "value", "Metallic", "Metallic"},
    {Occlusion, "bake", "AO", "bake type Ambient Occlusion"}, {Height, "height", "Height", "Height of the Displacement node"}, {Smoothness, "inverse", "Roughness", "1 - Roughness"},
    {Emissive, "color", "Emission Color", "Emission Color"}, {Opacity, "value", "Alpha", "Alpha"}};
// source: the maker's public manual, page "features", sections on channels and the output template editor
constexpr ToolMap kTextureCraftMaps[] = {
    {Color, "", "", "Base color"}, {Normal, "", "", "Normal, OpenGL"}, {Metallic, "", "", "Metallic"}, {Occlusion, "", "", "Ambient occlusion"},
    {Height, "", "", "Height"}, {Smoothness, "", "", "Roughness, inverted"}, {Emissive, "", "", "Emissive"}, {Opacity, "", "", "Opacity"}};
constexpr ToolMap kPlainMaps[] = {
    {Color, "", "", "colour"}, {Normal, "", "", "normals, green toward the upper edge"}, {Metallic, "", "", "metallic"}, {Occlusion, "", "", "occlusion"},
    {Height, "", "", "height"}, {Smoothness, "", "", "smoothness, which is 1 - roughness"}, {Emissive, "", "", "glow"}, {Opacity, "", "", "opacity"}};
const ToolMap& tool_map(ToolMaps maps, TextureMap map) {
    for (const ToolMap& m : maps) if (m.map == map) return m;
    return maps.front();
}
bool grey(TextureMap map) { return map == Opacity; }
std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return out;
}

// One line a file: its ending, the map it lives by, and for each of its channels: to, from, kind of map, name of the map.
std::string script_maps(ToolMaps maps) {
    std::string out;
    for (const OwnMap& own : kOwnMaps) {
        Array channels;
        const auto channel = [&](std::string_view to, std::string_view from, TextureMap map) {
            const ToolMap& m = tool_map(maps, map);
            channels.emplace_back(Array{Value(std::string(to)), Value(std::string(from)), Value(std::string(m.kind)), Value(std::string(m.name))});
        };
        if (own.map == Packed) for (std::size_t c = 0; c < 4; ++c) channel(std::string_view("RGBA").substr(c, 1), "L", assets::kMaskChannels[c]);
        else if (grey(own.map)) channel("L", "L", own.map);
        else for (const std::string_view c : {"R", "G", "B"}) channel(c, c, own.map);
        out += "    " + core::json::write(Value(Array{Value(std::string(own.ending)), Value(own.optional ? lower(tool_map(maps, own.map).name) : std::string()), Value(std::move(channels))})) + ",\n";
    }
    return out;
}
// `set`: what stands for the name of the set in the program's file names.
std::string hand_table(ToolMaps maps, std::string_view set) {
    std::string out = "| File name | Channels | What goes in |\n|---|---|---|\n";
    for (const OwnMap& own : kOwnMaps) {
        std::string what;
        if (own.map == Packed) for (std::size_t c = 0; c < 4; ++c) what += (c == 0 ? "" : ", ") + std::string(kChannelNames[c]) + " " + std::string(tool_map(maps, assets::kMaskChannels[c]).label);
        else what = tool_map(maps, own.map).label;
        out += "| `" + std::string(set) + std::string(own.ending) + "` | " + (own.map == Packed ? "R + G + B + A" : grey(own.map) ? "Gray" : "RGB") + " | " + what + " |\n";
    }
    return out;
}

// source: own, written from the maker's public manual: pages "export module", "TextureSet class", "Stack class", "ui module" and "Create a Python plugin"
constexpr std::string_view kPainterScript = R"PY(# Adds "Export to JAGE" to the File menu of Substance 3D Painter. It writes the maps of every texture set as JAGE reads them.
# Save this file as jage_export.py in the folder python/plugins of the program's own folder and choose jage_export in the Python menu.
import os

import substance_painter.export
import substance_painter.project
import substance_painter.textureset
import substance_painter.ui

FOLDER = @FOLDER@
# a file each: its ending, the channel it lives by, and for each of its channels: to, from, kind of map, name of the map
MAPS = [
@MAPS@]
# a stack without a height has these in place of the mask: a black channel would be a height as well
APART = [
    ["_Metallic", "metallic", [["L", "L", "documentMap", "metallic"]]],
    ["_AmbientOcclusion", "", [["L", "L", "virtualMap", "AO_Mixed"]]],
    ["_Glossiness", "", [["L", "L", "virtualMap", "Glossiness"]]]]
actions = []


def maps_of(texture_set, stack):
    """The files of one stack. A file whose channel is not there is left out, a packed channel without its map is black."""
    there = {channel.name.lower() for channel in stack.all_channels()}
    name = "$textureSet" + ("_" + stack.name() if stack.name() else "")
    tile = ".$udim" if texture_set.has_uv_tiles() else ""
    maps = []
    for ending, lives_by, channels in MAPS if "height" in there else [m for m in MAPS if m[0] != "_Mask"] + APART:
        if lives_by and lives_by not in there:
            continue
        rows = []
        for to, of, kind, source in channels:
            if kind == "documentMap" and source.lower() not in there:
                kind, source = "defaultMap", "black"
            rows.append({"destChannel": to, "srcChannel": of, "srcMapType": kind, "srcMapName": source})
        maps.append({"fileName": name + ending + tile, "channels": rows})
    return maps


def settings():
    presets, stacks = [], []
    for texture_set in substance_painter.textureset.all_texture_sets():
        for stack in texture_set.all_stacks():
            preset = "JAGE " + str(stack)
            presets.append({"name": preset, "maps": maps_of(texture_set, stack)})
            stacks.append({"rootPath": str(stack), "exportPreset": preset})
    parameters = {"fileFormat": "png", "bitDepth": "8", "dithering": True, "paddingAlgorithm": "infinite"}
    return {"exportPath": FOLDER, "exportShaderParams": False, "exportPresets": presets, "exportList": stacks,
            "exportParameters": [{"parameters": parameters}]}


def export_maps():
    if not substance_painter.project.is_open():
        print("JAGE: no project is open")
        return
    if not os.path.isdir(FOLDER):
        print("JAGE: there is no folder " + FOLDER + ", copy the script from the editor again")
        return
    result = substance_painter.export.export_project_textures(settings())
    print("JAGE: {0} files in {1}".format(sum(len(files) for files in result.textures.values()), FOLDER))
    if result.status != substance_painter.export.ExportStatus.Success:
        print("JAGE: " + result.message)


def start_plugin():
    try:
        from PySide6.QtGui import QAction
    except ImportError:  # before version 10.1
        from PySide2.QtWidgets import QAction
    action = QAction("Export to JAGE", triggered=export_maps)
    substance_painter.ui.add_action(substance_painter.ui.ApplicationMenu.File, action)
    actions.append(action)


def close_plugin():
    for action in actions:
        substance_painter.ui.delete_ui_element(action)
    actions.clear()


if __name__ == "__main__":
    start_plugin()
)PY";

// source: own, written from Blender's public Python API reference and manual: bpy.ops.object.bake, Image, ShaderNodeTree, "Command Line Arguments"
constexpr std::string_view kBlenderScript = R"PY(# Bakes the materials of a Blender file into the maps JAGE reads, a set for each material. It needs Blender 4.0 or newer.
# Save this file as jage_bake.py and run it without a window. Your Blender file stays as it is:
#   blender --background crate.blend --python-exit-code 1 --python jage_bake.py -- --size 2048 Crate
# After the last -- stand the edge of the pictures in pixels (else they are as large as the material's largest picture), --samples for the
# occlusion, and the names of the objects (else every mesh that is shown and rendered).
import argparse
import array
import math
import os
import re
import shutil
import sys
import tempfile

import bpy

FOLDER = @FOLDER@
# a file each: its ending, the map it lives by, and for each of its channels: to, from, kind of source, name of the source
MAPS = [
@MAPS@]
# a map that is left out while an input of the material has this value
LEFT_OUT = {"emission color": ("Emission Strength", 0.0), "alpha": ("Alpha", 1.0)}
BLACK, FLAT = (0.0, 0.0, 0.0, 1.0), (0.5, 0.5, 1.0, 1.0)


def stop(why):
    print("JAGE: " + why, file=sys.stderr, flush=True)
    sys.exit(1)


def feed(tree, to, source):
    """Gives the input `to` what the input `source` gets, a link or a value, or a plain number."""
    for link in list(to.links):
        tree.links.remove(link)
    if isinstance(source, float):
        to.default_value = source
    elif source.is_linked:
        tree.links.new(source.links[0].from_socket, to)
    else:
        to.default_value = source.default_value


class Surface:
    """A material, and beside each of its Principled BSDF nodes an Emission node that shows one input at a time."""

    def __init__(self, material):
        self.tree = tree = material.node_tree
        if tree is None:
            stop("{0} has no nodes".format(material.name))
        self.name = re.sub(r'[<>:"/\\|?*]', "_", material.name)
        self.tiles = set()
        sizes = [tuple(node.image.size) for node in tree.nodes if node.bl_idname == "ShaderNodeTexImage" and node.image is not None]
        self.size = max((size for size in sizes if size[0] > 0), key=lambda size: size[0] * size[1], default=(2048, 2048))
        output = tree.get_output_node("CYCLES")
        shaders, ahead = [], [output.inputs["Surface"]] if output is not None else []
        while ahead:
            for link in ahead.pop().links:
                node = link.from_node
                if node.bl_idname == "ShaderNodeBsdfPrincipled":
                    if node not in shaders:
                        shaders.append(node)
                elif node.bl_idname in ("ShaderNodeMixShader", "NodeReroute"):
                    ahead += [i for i in node.inputs if i.is_linked and (i.type == "SHADER" or node.bl_idname == "NodeReroute")]
                else:
                    stop("{0}: its node {1} cannot be read, only Principled BSDF and Mix Shader can".format(material.name, node.name))
        if not shaders:
            stop("{0} has no Principled BSDF on its Material Output".format(material.name))
        self.parts = []
        for shader in shaders:
            ends = [link.to_socket for link in shader.outputs["BSDF"].links]
            self.parts.append((shader, tree.nodes.new("ShaderNodeEmission"), tree.nodes.new("ShaderNodeMath"), ends))
            strength = shader.inputs["Emission Strength"]
            if not strength.is_linked and strength.default_value > 1.0:
                print("JAGE: {0} glows with a strength of {1:g}, its picture holds 1: give the rest to the material".format(material.name, strength.default_value))
        bump = list(output.inputs["Displacement"].links)
        self.height = bump[0].from_node.inputs["Height"] if bump and bump[0].from_node.bl_idname == "ShaderNodeDisplacement" else 0.5
        self.target = tree.nodes.new("ShaderNodeTexImage")
        tree.nodes.active = self.target

    def has(self, lives_by):
        if lives_by not in LEFT_OUT:
            return True
        name, value = LEFT_OUT[lives_by]
        return any(part[0].inputs[name].is_linked or part[0].inputs[name].default_value != value for part in self.parts)

    def show(self, kind, name):
        """Puts on the surface what is baked next: the material itself or one of its inputs."""
        for shader, light, number, ends in self.parts:
            for end in ends:
                self.tree.links.new(shader.outputs["BSDF"] if kind == "bake" else light.outputs["Emission"], end)
            if kind == "color":
                feed(self.tree, light.inputs["Color"], shader.inputs[name])
                strength = shader.inputs["Emission Strength"] if name == "Emission Color" else 1.0
                feed(self.tree, light.inputs["Strength"], strength if strength == 1.0 or strength.is_linked else min(strength.default_value, 1.0))
            elif kind != "bake":
                number.operation = "SUBTRACT" if kind == "inverse" else "ADD"
                number.inputs[0].default_value = 1.0 if kind == "inverse" else 0.0
                feed(self.tree, number.inputs[1], self.height if kind == "height" else shader.inputs[name])
                self.tree.links.new(number.outputs[0], light.inputs["Color"])
                feed(self.tree, light.inputs["Strength"], 1.0)


def find_tiles(ob, uvs, surfaces):
    """Gives each material of the object the UV tiles its faces lie in; returns the object's materials."""
    worn = []
    for face in ob.data.polygons:
        slot = ob.material_slots[face.material_index] if face.material_index < len(ob.material_slots) else None
        if slot is None or slot.material is None:
            stop("{0} has faces without a material".format(ob.name))
        if slot.material not in surfaces:
            surfaces[slot.material] = Surface(slot.material)
        surface = surfaces[slot.material]
        if surface not in worn:
            worn.append(surface)
        tile = []
        for axis in (0, 1):
            along = [uvs[2 * i + axis] for i in range(face.loop_start, face.loop_start + face.loop_total)]
            low, high = min(along), max(along)
            if low == high:
                break
            tile.append(math.floor((low + high) / 2))
            if low < tile[axis] - 0.001 or high > tile[axis] + 1.001 or not 0 <= tile[axis] < (10, 99)[axis]:
                stop("{0}: the UV map leaves its tile, so {1} repeats and has no picture of its own".format(ob.name, slot.material.name))
        if len(tile) == 2:
            surface.tiles.add(tuple(tile))
    return worn


def uv_map_at(ob, name, uvs, tile):
    """The UV map to bake into: the object's own for the first tile, for another one a copy moved by that tile."""
    if tile == (0, 0):
        return name
    maps = ob.data.uv_layers
    if "JAGE tile" not in maps and maps.new(name="JAGE tile") is None:
        stop("{0} has no room for one more UV map, take one away".format(ob.name))
    maps[name].active_render = True
    maps["JAGE tile"].uv.foreach_set("vector", array.array("f", [at - tile[i % 2] for i, at in enumerate(uvs)]))
    ob.data.update()
    return "JAGE tile"


def picture(size, color=False, alpha=False, fill=BLACK):
    image = bpy.data.images.new("JAGE", size[0], size[1], alpha=alpha, is_data=not color)
    image.pixels.foreach_set(array.array("f", fill) * (size[0] * size[1]))
    return image


def bake(ob, kind, name, samples, margin, uv_map):
    view = bpy.context.view_layer
    for other in view.objects:
        other.select_set(other == ob)
    view.objects.active = ob
    bpy.context.scene.cycles.samples = samples if name == "AO" else 1
    done = bpy.ops.object.bake(type=name if kind == "bake" else "EMIT", margin=margin, margin_type="EXTEND", use_selected_to_active=False, normal_space="TANGENT",
                               normal_r="POS_X", normal_g="POS_Y", normal_b="POS_Z", target="IMAGE_TEXTURES", save_mode="INTERNAL", use_clear=False, uv_layer=uv_map)
    if done != {"FINISHED"}:
        stop("Blender did not bake {0}".format(ob.name))


def write(path, size, channels, baked):
    """Puts the channels of one file together."""
    whole, sources = array.array("f", [1.0]) * (4 * size[0] * size[1]), {}
    for to, of, kind, name in channels:
        if name not in sources:
            sources[name] = array.array("f", [0.0]) * len(whole)
            baked[name].pixels.foreach_get(sources[name])
        for lane in (0, 1, 2) if to == "L" else ("RGBA".index(to),):
            whole[lane::4] = sources[name][max("RGBA".find(of), 0)::4]
    image = picture(size, channels[0][2] == "color", any(channel[0] == "A" for channel in channels))
    image.pixels.foreach_set(whole)
    image.filepath_raw = path
    image.file_format = "PNG"
    image.save()
    bpy.data.images.remove(image)


def main():
    if not bpy.app.background:
        raise RuntimeError("JAGE: this script changes the materials while it bakes. Run it without a window, its first lines say how")
    parser = argparse.ArgumentParser(prog="blender --background <file> --python jage_bake.py --")
    parser.add_argument("--size", type=int)
    parser.add_argument("--samples", type=int, default=128)
    parser.add_argument("objects", nargs="*")
    given = parser.parse_args(sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else [])
    if bpy.app.version < (4, 0, 0):
        stop("this script needs Blender 4.0 or newer")
    if not os.path.isdir(FOLDER):
        stop("there is no folder " + FOLDER + ", copy the script from the editor again")
    shown = [ob for ob in bpy.context.view_layer.objects if ob.type == "MESH" and ob.visible_get() and not ob.hide_render]
    for name in given.objects:
        if name not in [ob.name for ob in shown]:
            stop("no mesh with the name {0} is shown and rendered".format(name))
    chosen = [ob for ob in shown if not given.objects or ob.name in given.objects]
    if not chosen:
        stop("no mesh is shown and rendered")
    if bpy.context.object is not None and bpy.context.object.mode != "OBJECT":
        bpy.ops.object.mode_set(mode="OBJECT")
    bpy.context.scene.render.engine = "CYCLES"
    bpy.context.scene.cycles.use_denoising = False

    surfaces, objects = {}, []
    for ob in chosen:
        uv_map = ob.data.uv_layers.active_render
        if uv_map is None:
            stop("{0} has no UV map, unwrap it first".format(ob.name))
        uvs = array.array("f", [0.0]) * (2 * len(ob.data.loops))
        uv_map.uv.foreach_get("vector", uvs)
        objects.append((ob, uv_map.name, uvs, find_tiles(ob, uvs, surfaces)))
    everyone = list(surfaces.values())
    for surface in everyone:
        if not surface.tiles:
            stop("{0}: its faces have no area in the UV map".format(surface.name))
        if sum(surface.name.lower() == other.name.lower() for other in everyone) > 1:
            stop("two materials would write the files of {0}".format(surface.name))
        if given.size:
            surface.size = (given.size, given.size)
    margin = max(4, max(max(surface.size) for surface in everyone) // 128)

    # everything is baked before the first file reaches the folder, so the editor sees one export and not many
    with tempfile.TemporaryDirectory() as aside:
        files, unused = [], picture((4, 4))
        for tile in sorted({tile for surface in everyone for tile in surface.tiles}):
            places = [uv_map_at(ob, name, uvs, tile) for ob, name, uvs, worn in objects]
            for ending, lives_by, channels in MAPS:
                here = [surface for surface in everyone if tile in surface.tiles and surface.has(lives_by)]
                wearers = [(part[0], place) for part, place in zip(objects, places) if any(surface in here for surface in part[3])]
                baked = {surface: {} for surface in here}
                for kind, name in dict.fromkeys((channel[2], channel[3]) for channel in channels):
                    for surface in everyone:
                        surface.show(kind, name)
                        surface.target.image = unused
                        if surface in here:
                            surface.target.image = baked[surface][name] = picture(surface.size, kind == "color", fill=FLAT if name == "NORMAL" else BLACK)
                    # the margin of one object may cover its neighbour in the picture: a second round without one puts that right
                    for border in (margin, 0) if len(wearers) > 1 else (margin,):
                        for ob, place in wearers:
                            bake(ob, kind, name, given.samples, border, place)
                for surface in here:
                    number = "" if surface.tiles == {(0, 0)} else ".{0}".format(1001 + tile[0] + 10 * tile[1])
                    files.append(surface.name + ending + number + ".png")
                    write(os.path.join(aside, files[-1]), surface.size, channels, baked[surface])
                    for image in baked[surface].values():
                        bpy.data.images.remove(image)
        for name in files:
            shutil.copyfile(os.path.join(aside, name), os.path.join(FOLDER, name))
    print("JAGE: {0} files in {1}".format(len(files), FOLDER))


if __name__ == "__main__":
    main()
)PY";

std::string filled(std::string_view text, std::string_view key, const std::string& with) {
    std::string out(text);
    if (const std::size_t at = out.find(key); at != std::string::npos) out.replace(at, key.size(), with);
    return out;
}
std::string with_maps(std::string_view script, ToolMaps maps, const std::string& folder) { return filled(filled(script, "@MAPS@", script_maps(maps)), "@FOLDER@", core::json::write(Value(folder))); }

std::string painter_script(const std::string& folder) { return with_maps(kPainterScript, kPainterMaps, folder); }
std::string painter_table() { return hand_table(kPainterMaps, "$textureSet"); }
std::string blender_script(const std::string& folder) { return with_maps(kBlenderScript, kBlenderMaps, folder); }
std::string blender_table() { return hand_table(kBlenderMaps, "<material>"); }

// source: the maker's public manual, page "control protocol", section "CLI"; the manual names no file of this preset, so none is named here
std::string texturecraft_script(const std::string& folder) { return "texturecraft-cli export project.tcraft " + assets::shell_word(platform::normalize(folder)) + " --preset \"Unreal Engine (Packed)\" --format png\n"; }
std::string texturecraft_table() { return hand_table(kTextureCraftMaps, "$textureSet"); }

constexpr TextureTool kTools[] = {
    {"substance-painter", "Substance 3D Painter", "jage_export.py", &painter_script, &painter_table},
    {"blender", "Blender", "jage_bake.py", &blender_script, &blender_table},
    {"texturecraft", "TextureCraft", "", &texturecraft_script, &texturecraft_table},
};
}  // namespace

std::string texture_table() { return hand_table(kPlainMaps, "<name>"); }
std::span<const TextureTool> texture_tools() noexcept { return kTools; }
const TextureTool* find_texture_tool(std::string_view id) noexcept {
    for (const TextureTool& t : kTools) if (t.id == id) return &t;
    return nullptr;
}
std::string texture_tool_ids() {
    std::string out;
    for (const TextureTool& t : kTools) out += (out.empty() ? "" : ", ") + std::string(t.id);
    return out;
}
std::size_t texture_tool_of(std::string_view program) noexcept {
    const std::string name = lower(program);
    for (std::size_t i = 0; i < std::size(kTools); ++i) if (!name.empty() && (name == kTools[i].id || name == lower(kTools[i].title))) return i;
    return 0;
}

}  // namespace jage::editor
