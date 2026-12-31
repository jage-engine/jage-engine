"""Writes three humanoid rigs of our own proportions in the naming styles the mapper meets (manual 32, "Avatars"):
suffix-rig (B-upperArm.L, y along the bone, T-pose), prefix-rig (LeftForeArm, a guard stance as rest pose) and
numbered-rig (Shoulder_L, Thumb_01 under both hands, x along the bone, eyes, end bones). Usage: python3 make_naming_rigs.py"""
import json
import math
import pathlib

HERE = pathlib.Path(__file__).resolve().parent
FINGERS = ("Thumb", "Index", "Middle", "Ring", "Little")
PARTS = ("Proximal", "Intermediate", "Distal")


def body(arm_down, arm_forward):
    """Joint positions by slot, metres, y up, facing +z, the left side at +x."""
    p = {"Hips": (0, 0.94, 0), "Spine": (0, 1.05, 0.01), "Chest": (0, 1.18, 0.01), "UpperChest": (0, 1.31, 0), "Neck": (0, 1.45, -0.01),
         "Head": (0, 1.55, 0.01), "Jaw": (0, 1.57, 0.04), "Eyes": (0, 1.64, 0.09), "Eyebrows": (0, 1.67, 0.1)}
    down, forward = math.radians(arm_down), math.radians(arm_forward)
    d = (math.cos(down) * math.cos(forward), -math.sin(down), math.cos(down) * math.sin(forward))
    for side, s in (("Left", 1), ("Right", -1)):
        def out(start, along, rise=0.0, front=0.0):
            return (s * (start[0] + d[0] * along), start[1] + d[1] * along + rise, start[2] + d[2] * along + front)
        root = (0.17, 1.4, -0.01)
        p[side + "Shoulder"] = (s * 0.03, 1.39, 0.0)
        p[side + "UpperArm"], p[side + "LowerArm"], p[side + "Hand"] = out(root, 0), out(root, 0.27), out(root, 0.52)
        for i, finger in enumerate(FINGERS):
            for k, part in enumerate(PARTS):
                along = 0.55 + 0.03 * k if finger == "Thumb" else 0.61 + 0.032 * k
                p[side + finger + part] = out(root, along, -0.015 if finger == "Thumb" else 0, 0.045 - 0.022 * i)
            p[side + finger + "End"] = out(root, 0.64 if finger == "Thumb" else 0.71, -0.015 if finger == "Thumb" else 0, 0.045 - 0.022 * i)
        p[side + "UpperLeg"], p[side + "LowerLeg"] = (s * 0.1, 0.9, 0), (s * 0.105, 0.5, 0.01)
        p[side + "Foot"], p[side + "Toes"], p[side + "ToesEnd"] = (s * 0.11, 0.09, -0.02), (s * 0.115, 0.02, 0.11), (s * 0.115, 0.02, 0.18)
    return p


def qmul(a, b):
    return (a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1], a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
            a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3], a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2])


def conj(q):
    return (-q[0], -q[1], -q[2], q[3])


def turn(q, v):
    return qmul(qmul(q, (*v, 0.0)), conj(q))[:3]


def towards(axis, d):
    """The shortest rotation that turns the unit axis to the direction d."""
    n = math.sqrt(sum(c * c for c in d))
    d = tuple(c / n for c in d)
    dot = sum(a * b for a, b in zip(axis, d))
    if dot < -0.9999:
        return (0.0, 0.0, 1.0, 0.0)
    q = (axis[1] * d[2] - axis[2] * d[1], axis[2] * d[0] - axis[0] * d[2], axis[0] * d[1] - axis[1] * d[0], 1 + dot)
    n = math.sqrt(sum(c * c for c in q))
    return tuple(c / n for c in q)


def write(name, pose, axis, bones):
    """bones: (bone name, parent index, position slot or None for the origin, humanoid slot or None)."""
    at = [pose[b[2]] if b[2] else (0.0, 0.0, 0.0) for b in bones]
    world = []
    for i, (_, parent, slot, _) in enumerate(bones):
        child = next((k for k, b in enumerate(bones) if b[1] == i), None)
        if slot is None:
            world.append((0.0, 0.0, 0.0, 1.0))
        elif child is None:
            world.append(world[parent])
        else:
            world.append(towards(axis, tuple(a - b for a, b in zip(at[child], at[i]))))
    out = []
    for i, (bone, parent, _, _) in enumerate(bones):
        q = (0.0, 0.0, 0.0, 1.0) if parent < 0 else conj(world[parent])
        base = (0.0, 0.0, 0.0) if parent < 0 else at[parent]
        t = turn(q, tuple(a - b for a, b in zip(at[i], base)))
        r = qmul(q, world[i])
        out.append({"name": bone, "parent": parent, "t": [round(c, 6) + 0.0 for c in t], "r": [round(c, 6) + 0.0 for c in r], "s": [1.0, 1.0, 1.0]})
    lowest = min(p[1] for p, b in zip(at, bones) if b[2])
    doc = {"format": "jage-avatar", "version": 1, "name": name, "profile": "humanoid", "height": round(pose["Hips"][1] - lowest, 6), "bones": out,
           "map": [{"slot": b[3], "bone": b[0]} for b in bones if b[3]]}
    (HERE / (name + ".avatar.json")).write_text(json.dumps(doc, indent=1) + "\n", encoding="utf-8")


class Rig:
    def __init__(self, *roots):
        self.bones = []
        for i, r in enumerate(roots):
            self.bones.append((r, i - 1, None, None))

    def add(self, name, parent, at, slot=True):
        self.bones.append((name, parent, at, at if slot else None))
        return len(self.bones) - 1

    def chain(self, parent, *links):
        for name, at, *slot in links:
            parent = self.add(name, parent, at, slot[0] if slot else True)
        return parent


def suffix_rig():
    r = Rig("Figure", "Rig", "B-root")
    hips = r.add("B-hips", 2, "Hips")
    chest = r.chain(hips, ("B-spine", "Spine"), ("B-chest", "Chest"))
    r.chain(chest, ("B-neck", "Neck"), ("B-head", "Head"), ("B-jaw", "Jaw"))
    for side, s in (("Left", "L"), ("Right", "R")):
        hand = r.chain(chest, (f"B-shoulder.{s}", side + "Shoulder"), (f"B-upperArm.{s}", side + "UpperArm"), (f"B-forearm.{s}", side + "LowerArm"), (f"B-hand.{s}", side + "Hand"))
        for finger, style in (("Index", "indexFinger"), ("Middle", "middleFinger"), ("Little", "pinky"), ("Ring", "ringFinger"), ("Thumb", "thumb")):
            r.chain(hand, *((f"B-{style}0{k + 1}.{s}", side + finger + part) for k, part in enumerate(PARTS)))
    for side, s in (("Left", "L"), ("Right", "R")):
        r.chain(hips, (f"B-thigh.{s}", side + "UpperLeg"), (f"B-shin.{s}", side + "LowerLeg"), (f"B-foot.{s}", side + "Foot"), (f"B-toe.{s}", side + "Toes"))
    write("suffix-rig", body(0, 0), (0.0, 1.0, 0.0), r.bones)


def prefix_rig():
    r = Rig("Root")
    hips = r.add("Hips", 0, "Hips")
    chest = r.chain(hips, ("Spine", "Spine"), ("Spine1", "Chest"))
    for side in ("Left", "Right"):
        hand = r.chain(chest, (side + "Shoulder", side + "Shoulder"), (side + "Arm", side + "UpperArm"), (side + "ForeArm", side + "LowerArm"), (side + "Hand", side + "Hand"))
        for finger in ("Index", "Middle", "Little", "Ring", "Thumb"):
            style = "Pinky" if finger == "Little" else finger
            r.chain(hand, *((f"{side}Hand{style}{k + 1}", side + finger + part) for k, part in enumerate(PARTS)))
        if side == "Left":
            r.chain(chest, ("Neck", "Neck"), ("Head", "Head"))
    for side in ("Left", "Right"):
        r.chain(hips, (side + "UpLeg", side + "UpperLeg"), (side + "Leg", side + "LowerLeg"), (side + "Foot", side + "Foot"), (side + "ToeBase", side + "Toes"))
    write("prefix-rig", body(20, 55), (0.0, 1.0, 0.0), r.bones)


def numbered_rig():
    r = Rig("Root")
    hips = r.add("Hips", 0, "Hips")
    chest = r.chain(hips, ("Spine_01", "Spine"), ("Spine_02", "Chest"), ("Spine_03", "UpperChest"))
    head = r.chain(chest, ("Neck", "Neck"), ("Head", "Head"))
    r.add("Eyes", head, "Eyes", False)
    r.add("Eyebrows", head, "Eyebrows", False)
    for side, s in (("Left", "L"), ("Right", "R")):
        hand = r.chain(chest, (f"Clavicle_{s}", side + "Shoulder"), (f"Shoulder_{s}", side + "UpperArm"), (f"Elbow_{s}", side + "LowerArm"), (f"Hand_{s}", side + "Hand"))
        r.chain(hand, *((f"Thumb_0{k + 1}", side + "Thumb" + part) for k, part in enumerate(PARTS)))
        for finger, style in (("Index", "IndexFinger"), ("Middle", "Finger")):
            r.chain(hand, *((f"{style}_0{k + 1}", side + finger + part) for k, part in enumerate(PARTS)), (f"{style}_04", side + finger + "End", False))
    for side, s in (("Right", "R"), ("Left", "L")):
        r.chain(hips, (f"UpperLeg_{s}", side + "UpperLeg"), (f"LowerLeg_{s}", side + "LowerLeg"), (f"Ankle_{s}", side + "Foot"), (f"Ball_{s}", side + "Toes"), (f"Toes_{s}", side + "ToesEnd", False))
    write("numbered-rig", body(0, 0), (1.0, 0.0, 0.0), r.bones)


suffix_rig()
prefix_rig()
numbered_rig()
