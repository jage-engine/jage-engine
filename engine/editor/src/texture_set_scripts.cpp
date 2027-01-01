// What makes another program write JAGE's maps: a script or a command line to start there, and the table for its export window.
// Scripts and tables are written from one list, kOwnMaps (manual 10, "Textures from other programs").
#include <span>
#include <string>
#include <string_view>

#include "jage/assets/texture_names.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/texture_sets.hpp"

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

// Where a program keeps what one of our channels holds. source: the maker's public Python manual, page "export module", and its export window
struct ToolMap {
    TextureMap map;
    std::string_view kind, name, label;
};
constexpr ToolMap kPainterMaps[] = {
    {Color, "documentMap", "baseColor", "Base Color"}, {Normal, "virtualMap", "Normal_OpenGL", "Normal OpenGL"}, {Metallic, "documentMap", "metallic", "Metallic"},
    {Occlusion, "virtualMap", "AO_Mixed", "Mixed AO"}, {Height, "documentMap", "height", "Height"},              {Smoothness, "virtualMap", "Glossiness", "Glossiness"},
    {Emissive, "documentMap", "emissive", "Emissive"}, {Opacity, "documentMap", "opacity", "Opacity"}};
const ToolMap& painter_map(TextureMap map) {
    for (const ToolMap& m : kPainterMaps) if (m.map == map) return m;
    return kPainterMaps[0];
}
bool grey(TextureMap map) { return map == Opacity; }
std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return out;
}

// One line a file: its ending, the channel it lives by, and for each of its channels: to, from, kind of map, name of the map.
std::string painter_maps() {
    std::string out;
    for (const OwnMap& own : kOwnMaps) {
        Array channels;
        const auto channel = [&](std::string_view to, std::string_view from, TextureMap map) {
            const ToolMap& m = painter_map(map);
            channels.emplace_back(Array{Value(std::string(to)), Value(std::string(from)), Value(std::string(m.kind)), Value(std::string(m.name))});
        };
        if (own.map == Packed) for (std::size_t c = 0; c < 4; ++c) channel(std::string_view("RGBA").substr(c, 1), "L", assets::kMaskChannels[c]);
        else if (grey(own.map)) channel("L", "L", own.map);
        else for (const std::string_view c : {"R", "G", "B"}) channel(c, c, own.map);
        out += "    " + core::json::write(Value(Array{Value(std::string(own.ending)), Value(own.optional ? lower(painter_map(own.map).name) : std::string()), Value(std::move(channels))})) + ",\n";
    }
    return out;
}
std::string painter_table() {
    std::string out = "| File name | Channels | What goes in |\n|---|---|---|\n";
    for (const OwnMap& own : kOwnMaps) {
        std::string what;
        if (own.map == Packed) for (std::size_t c = 0; c < 4; ++c) what += (c == 0 ? "" : ", ") + std::string(kChannelNames[c]) + " " + std::string(painter_map(assets::kMaskChannels[c]).label);
        else what = painter_map(own.map).label;
        out += "| `$textureSet" + std::string(own.ending) + "` | " + (own.map == Packed ? "R + G + B + A" : grey(own.map) ? "Gray" : "RGB") + " | " + what + " |\n";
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
actions = []


def maps_of(texture_set, stack):
    """The files of one stack. A file whose channel is not there is left out, a packed channel without its map is black."""
    there = {channel.name.lower() for channel in stack.all_channels()}
    name = "$textureSet" + ("_" + stack.name() if stack.name() else "")
    tile = ".$udim" if texture_set.has_uv_tiles() else ""
    maps = []
    for ending, lives_by, channels in MAPS:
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

std::string filled(std::string_view text, std::string_view key, const std::string& with) {
    std::string out(text);
    if (const std::size_t at = out.find(key); at != std::string::npos) out.replace(at, key.size(), with);
    return out;
}
std::string painter_script(const std::string& folder) { return filled(filled(kPainterScript, "@MAPS@", painter_maps()), "@FOLDER@", core::json::write(Value(folder))); }

constexpr TextureTool kTools[] = {
    {"substance-painter", "Substance 3D Painter", "jage_export.py", &painter_script, &painter_table},
};
}  // namespace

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
