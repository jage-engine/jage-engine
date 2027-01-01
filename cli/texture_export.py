#!/usr/bin/env python3
"""What `jage textureset script` prints for a painting program: the script for Substance 3D Painter, run against a stand-in of its Python
interface, and the command line for TextureCraft.

The stand-in knows the fields, map names and values the maker's public manual names ("export module", "Full json_config dict possibilities") and
refuses every other one. It writes a small PNG a file, and JAGE brings them in as sets.
Usage: texture_export.py <jage executable>"""
import enum
import io
import contextlib
import json
import os
from pathlib import Path
import shlex
import struct
import subprocess
import sys
import types
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

JAGE = os.path.abspath(sys.argv[1])
# grey values of the maps the stand-in paints
VALUES = {"basecolor": 200, "metallic": 10, "height": 30, "emissive": 90, "opacity": 250, "ao_mixed": 20, "glossiness": 40, "normal_opengl": 128, "black": 0, "white": 255}
DOCUMENT = set("""basecolor height specular opacity emissive displacement glossiness roughness anisotropylevel anisotropyangle transmissive scattering
 reflection ior metallic normal ambientocclusion diffuse specularlevel blendingmask user0 user1 user2 user3 user4 user5 user6 user7""".split())
NAMES = {"documentMap": DOCUMENT,
         "meshMap": {"ambient_occlusion", "id", "curvature", "normal_base", "world_space_normals", "position", "thickness"},
         "virtualMap": {"normal_opengl", "normal_directx", "ao_mixed", "diffuse", "specular", "glossiness", "unity4diff", "unity4gloss", "reflection", "1/ior",
                        "glossiness2", "f0", "view_2d"},
         "defaultMap": {"black", "white"}}


def fields(value, where, needed, optional=()):
    for key in value:
        if key not in needed and key not in optional:
            raise ValueError(f"{where}: unknown field {key}")
    for key in needed:
        if key not in value:
            raise ValueError(f"{where}: no {key}")


def check_parameters(p):
    fields(p, "parameters", (), ("fileFormat", "bitDepth", "dithering", "sizeLog2", "paddingAlgorithm", "dilationDistance"))
    if p.get("paddingAlgorithm", "infinite") not in ("passthrough", "color", "transparent", "diffusion", "infinite"):
        raise ValueError("paddingAlgorithm")
    if not isinstance(p.get("bitDepth", ""), str) or not isinstance(p.get("dithering", False), bool):
        raise ValueError("parameters: wrong type")


def check(config, sets):
    """The configuration as the manual describes it; returns (root path, map, parameters) of each file."""
    fields(config, "config", ("exportPath", "exportShaderParams", "exportList"), ("defaultExportPreset", "exportPresets", "exportParameters"))
    presets = {}
    for preset in config.get("exportPresets", []):
        fields(preset, "exportPresets", ("name", "maps"))
        presets[preset["name"]] = preset["maps"]
        for m in preset["maps"]:
            fields(m, "maps", ("fileName", "channels"), ("parameters",))
            to = "".join(sorted(c["destChannel"] for c in m["channels"]))
            if to.replace("A", "") not in ("BGR", "L"):
                raise ValueError(f"{m['fileName']}: channels {to}")
            for c in m["channels"]:
                fields(c, "channels", ("destChannel", "srcChannel", "srcMapType", "srcMapName"))
                if c["srcChannel"] not in "LRGBA" or c["srcMapName"].lower() not in NAMES[c["srcMapType"]]:
                    raise ValueError(f"{m['fileName']}: no {c['srcMapType']} {c['srcMapName']}")
    base = {}
    for rule in config.get("exportParameters", []):
        fields(rule, "exportParameters", (), ("filter", "parameters"))
        fields(rule.get("filter", {}), "filter", (), ("dataPaths", "outputMaps", "uvTiles"))
        check_parameters(rule.get("parameters", {}))
        base.update(rule.get("parameters", {}))
    known = {str(stack): stack for s in sets for stack in s.all_stacks()}
    out = []
    for part in config["exportList"]:
        fields(part, "exportList", ("rootPath",), ("filter", "exportPreset"))
        for m in presets[part.get("exportPreset", config.get("defaultExportPreset"))]:
            p = dict(base, **m.get("parameters", {}))
            for key in ("fileFormat", "bitDepth", "dithering", "paddingAlgorithm"):
                if key not in p:
                    raise ValueError(f"{m['fileName']}: {key} is not defined")
            out.append((known[part["rootPath"]], m))
    return out


def png(channels):
    """4 x 4 texels of one value: grey, RGB or RGBA."""
    kind = {1: 0, 3: 2, 4: 6}[len(channels)]
    rows = (b"\0" + bytes(channels) * 4) * 4

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 4, 4, 8, kind, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")


class Channel(enum.Enum):
    BaseColor, Height, Metallic, Roughness, Normal, Emissive, Opacity = range(7)


class Stack:
    def __init__(self, owner, name, channels):
        self.owner, self._name, self.channels = owner, name, channels

    def name(self):
        return self._name

    def all_channels(self):
        return {c: object() for c in self.channels}

    def __str__(self):
        return self.owner.name + ("/" + self._name if self._name else "")


class TextureSet:
    def __init__(self, name, tiles, **stacks):
        self.name, self.tiles = name, tiles
        self.stacks = [Stack(self, key if key != "only" else "", value) for key, value in stacks.items()]

    def has_uv_tiles(self):
        return bool(self.tiles)

    def all_stacks(self):
        return self.stacks


class Status(enum.Enum):
    Success, Cancelled, Warning, Error = range(4)


def install(sets):
    """Puts the stand-in where the script imports it; returns the File menu and the pictures written, by file name."""
    menu, written = [], {}

    def export_project_textures(config):
        files = {}
        for stack, m in check(config, sets):
            for tile in stack.owner.tiles or [None]:
                name = m["fileName"].replace("$textureSet", stack.owner.name).replace("$udim", str(tile)) + ".png"
                if "$" in name:
                    raise ValueError(f"unknown wildcard in {name}")
                at = {c["destChannel"]: VALUES[c["srcMapName"].lower()] for c in m["channels"]}
                written[name] = [at[c] for c in "LRGBA" if c in at]
                path = os.path.join(config["exportPath"], name)
                Path(path).write_bytes(png(written[name]))
                files.setdefault((stack.owner.name, stack.name()), []).append(path)
        return types.SimpleNamespace(status=Status.Success, message="", textures=files)

    class QAction:
        def __init__(self, text, triggered):
            self.text, self.trigger = text, triggered

    def module(name, **members):
        m = types.ModuleType(name)
        m.__dict__.update(members)
        sys.modules[name] = m
        parent, _, child = name.rpartition(".")
        if parent:
            setattr(sys.modules[parent], child, m)

    module("substance_painter")
    module("substance_painter.export", export_project_textures=export_project_textures, ExportStatus=Status)
    module("substance_painter.project", is_open=lambda: True)
    module("substance_painter.textureset", all_texture_sets=lambda: sets)
    module("substance_painter.ui", ApplicationMenu=types.SimpleNamespace(File="File"), add_action=lambda where, action: menu.append(action), delete_ui_element=menu.remove)
    module("PySide6")
    module("PySide6.QtGui", QAction=QAction)
    return menu, written


def jage(*args):
    done = subprocess.run([JAGE, *args], capture_output=True, text=True, encoding="utf-8")
    if done.returncode != 0:
        sys.exit(f"jage {' '.join(args)}: exit {done.returncode}\n{done.stdout}{done.stderr}")
    return done.stdout


def answer(text):
    return json.loads(text[text.index("{"):])


def check_guide():
    """The tables of the guide are the ones the command prints, one for each program and one for every other (manual 10, "Textures from other programs")."""
    guide = (Path(__file__).resolve().parent.parent / "docs" / "manual" / "10-assets.md").read_text(encoding="utf-8")
    tools = subprocess.run([JAGE, "textureset", "script", "--tool", "none", "--table"], capture_output=True, text=True).stderr.strip().partition("one of ")[2].split(", ")
    assert "blender" in tools, tools
    for name in ([], *(["--tool", tool] for tool in tools)):
        table = jage("textureset", "script", *name, "--table")
        assert guide.count(table) == 1, f"docs/manual/10-assets.md does not hold this table of jage textureset script {' '.join(name)} --table once:\n{table}"


def main():
    check_guide()
    with temp_dir("texture-export") as root:
        project = os.path.join(str(root), "game")
        jage("scene", "project-create", project, "Game")
        folder = os.path.join(project, "assets", "props")
        os.makedirs(folder)
        script = jage("textureset", "script", "--tool", "substance-painter", "--project", project, "--folder", "props")
        here = subprocess.run([JAGE, "edit", "textureset.script", "--project", ".", 'tool="substance-painter"', 'folder="props"'], capture_output=True, text=True, cwd=project)
        assert here.returncode == 0 and os.path.isabs(answer(here.stdout)["folder"]), here.stdout + here.stderr
        every = list(Channel)
        plain = [Channel.BaseColor, Channel.Roughness, Channel.Normal]
        menu, written = install([TextureSet("Wood", [], only=every), TextureSet("Iron", [1001, 1002], only=plain), TextureSet("Car", [], Paint=plain)])
        space = {"__name__": "__main__"}
        exec(compile(script, "jage_export.py", "exec"), space)
        assert [a.text for a in menu] == ["Export to JAGE"], menu
        with contextlib.redirect_stdout(io.StringIO()) as said:
            menu[0].trigger()
        assert "17 files" in said.getvalue(), said.getvalue()
        assert written["Wood_Mask.png"] == [10, 20, 30, 40], written["Wood_Mask.png"]  # metallic, occlusion, height, smoothness
        # a stack without a height gets no mask with a black one
        assert written["Iron_AmbientOcclusion.1002.png"] == [20] and written["Car_Paint_Glossiness.png"] == [40] and "Car_Paint_BaseColor.png" in written, sorted(written)
        assert not [name for name in written if "_Mask" in name and not name.startswith("Wood")] and "Iron_Metallic.1001.png" not in written, sorted(written)
        assert written["Wood_Opacity.png"] == [250] and "Iron_Emissive.1001.png" not in written, sorted(written)
        # a field the manual does not name is refused, so the run above says that the script has none
        wrong = space["settings"]()
        wrong["exportParameters"][0]["parameters"]["gamma"] = 1
        try:
            sys.modules["substance_painter.export"].export_project_textures(wrong)
            sys.exit("the stand-in took an unknown field")
        except ValueError as e:
            assert "gamma" in str(e), e
        space["close_plugin"]()
        assert not menu, menu

        made = answer(jage("textureset", "import", "--project", project, *["assets/props/" + name for name in sorted(written)]))
        assert len(made["sets"]) == 4 and not any(s["questions"] for s in made["sets"]), made
        wood = answer(jage("textureset", "show", "--project", project, "props/Wood.textureset.json"))
        assert [(m.get("file"), m.get("channel"), m.get("inverted")) for m in wood["mask"]] == [("Wood_Mask.png", c, False) for c in "rgba"], wood
        assert not wood["packed"] and wood["materials"] == ["props/Wood.material.json"], wood
        iron = answer(jage("textureset", "show", "--project", project, "props/Iron_1001.textureset.json"))
        assert ["file" in channel for channel in iron["mask"]] == [False, True, False, True], iron

        # TextureCraft: the arguments its manual shows for an export, and the folder as one word of the shell
        odd = os.path.join(project, "assets", "Ted's props")
        os.makedirs(odd)
        words = shlex.split(jage("textureset", "script", "--tool", "texturecraft", "--project", project, "--folder", "Ted's props"))
        assert words[:3] == ["texturecraft-cli", "export", "project.tcraft"] and os.path.samefile(words[3], odd), words
        assert words[4:] == ["--preset", "Unreal Engine (Packed)", "--format", "png"], words
    print("texture-export-ok")


if __name__ == "__main__":
    main()
