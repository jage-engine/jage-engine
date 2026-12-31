#!/usr/bin/env python3
"""Writes the MagicaVoxel fixtures of engine/assets/tests/fixtures/vox (manual 10, "Voxel models"): python3 vox_fixtures.py <folder>.

single.vox is one 4x3x2 model of five voxels with no RGBA chunk and no scene graph (default palette).
plate.vox is a 4x4x1 plate, its left two columns in a red and its right two in a green (the renderer's vertex colour check).
scene.vox is version 200: two models, a palette, a scene graph of two named transforms under a group (one rotated by the manual's example byte),
a material chunk that makes colour 3 emissive and a layer.
"""
import os
import struct
import sys


def chunk(tag, content=b"", children=b""):
    return tag + struct.pack("<II", len(content), len(children)) + content + children


def string(text):
    data = text.encode()
    return struct.pack("<i", len(data)) + data


def dictionary(pairs):
    out = struct.pack("<i", len(pairs))
    for key, value in pairs:
        out += string(key) + string(value)
    return out


def model(size, voxels):
    xyzi = struct.pack("<I", len(voxels)) + b"".join(struct.pack("<BBBB", *v) for v in voxels)
    return chunk(b"SIZE", struct.pack("<III", *size)) + chunk(b"XYZI", xyzi)


def transform(node, child, name, rotation, translation, layer=0):
    attrs = [("_name", name)] if name else []
    frame = []
    if rotation is not None:
        frame.append(("_r", str(rotation)))
    if translation is not None:
        frame.append(("_t", " ".join(str(t) for t in translation)))
    return chunk(b"nTRN", struct.pack("<i", node) + dictionary(attrs) + struct.pack("<iiii", child, -1, layer, 1) + dictionary(frame))


def group(node, children):
    return chunk(b"nGRP", struct.pack("<i", node) + dictionary([]) + struct.pack("<i", len(children)) + b"".join(struct.pack("<i", c) for c in children))


def shape(node, model_id):
    return chunk(b"nSHP", struct.pack("<i", node) + dictionary([]) + struct.pack("<ii", 1, model_id) + dictionary([]))


def palette(colours):
    entries = list(colours) + [(0, 0, 0, 255)] * (256 - len(colours))
    return chunk(b"RGBA", b"".join(struct.pack("<BBBB", *c) for c in entries))


def file(version, main_children):
    return b"VOX " + struct.pack("<I", version) + chunk(b"MAIN", b"", main_children)


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    single = model((4, 3, 2), [(0, 0, 0, 1), (1, 0, 0, 1), (2, 0, 0, 2), (0, 1, 0, 2), (0, 0, 1, 1)])
    with open(os.path.join(out, "single.vox"), "wb") as f:
        f.write(file(150, single))
    plate = [(x, y, 0, 1 if x < 2 else 2) for y in range(4) for x in range(4)]
    with open(os.path.join(out, "plate.vox"), "wb") as f:
        f.write(file(150, model((4, 4, 1), plate) + palette([(230, 20, 20, 255), (20, 200, 20, 255)])))
    colours = [(255, 0, 0, 255), (0, 255, 0, 255), (255, 255, 0, 255), (0, 0, 255, 255)]
    children = model((2, 2, 2), [(0, 0, 0, 1), (1, 0, 0, 1), (0, 1, 0, 3), (1, 1, 1, 2)]) + model((3, 1, 1), [(0, 0, 0, 4), (1, 0, 0, 4), (2, 0, 0, 4)])
    children += palette(colours)
    children += transform(0, 1, "", None, None) + group(1, [2, 4]) + transform(2, 3, "left", None, (-4, 0, 1)) + shape(3, 0) + transform(4, 5, "right", 105, (5, 2, 1)) + shape(5, 1)
    children += chunk(b"MATL", struct.pack("<i", 3) + dictionary([("_type", "_emit"), ("_emit", "0.5"), ("_flux", "2")]))
    children += chunk(b"LAYR", struct.pack("<i", 0) + dictionary([("_name", "main")]) + struct.pack("<i", -1))
    with open(os.path.join(out, "scene.vox"), "wb") as f:
        f.write(file(200, children))


main()
