# Writes step.clip.json, vault.clip.json and mantle.clip.json beside this file: the traversal test clips (manual 32, "Traversal"),
# closed-form root paths and a spine lean, no third-party content. The first window of a vault and a mantle may move the root
# 0.3 m aside, so an approach up to 45 degrees off the face's normal reaches its targets. Each window that pins a hand starts
# where the root stands at the same place against the edge at every height, so the hand reaches it.
# Run: python3 make_traversal_clips.py [--check]
import json
import math
import os
import sys

RATE = 30


def smooth(u):
    u = min(1.0, max(0.0, u))
    return u * u * (3 - 2 * u)


def piecewise(t, segments):
    for t0, t1, v0, v1 in segments:
        if t <= t1:
            return v0 + (v1 - v0) * smooth((t - t0) / (t1 - t0))
    return segments[-1][3]


def curve(duration, f):
    frames = round(duration * RATE)
    times = [k / RATE for k in range(frames + 1)]
    values = [f(t) for t in times]
    keys = []
    for k, t in enumerate(times):
        a = values[max(0, k - 1)]
        b = values[min(frames, k + 1)]
        span = times[min(frames, k + 1)] - times[max(0, k - 1)]
        slope = (b - a) / span if span > 0 else 0.0
        keys.append([round(t, 6), round(values[k], 6), round(slope, 6), round(slope, 6)])
    return keys


def rotation_curves(duration, axis, degrees):
    half = lambda t: math.radians(degrees(t)) / 2
    parts = [lambda t: 0.0, lambda t: 0.0, lambda t: 0.0]
    parts[axis] = lambda t: math.sin(half(t))
    return [curve(duration, parts[0]), curve(duration, parts[1]), curve(duration, parts[2]), curve(duration, lambda t: math.cos(half(t)))]


def clip(name, duration, y, z, yaw_degrees, lean_degrees, warp):
    root = {"bone": "root", "t": [curve(duration, lambda t: 0.0), curve(duration, y), curve(duration, z)], "r": rotation_curves(duration, 1, yaw_degrees)}
    spine = {"bone": "Spine", "t": [curve(duration, lambda t: 0.0), curve(duration, lambda t: 0.15), curve(duration, lambda t: 0.0)],
             "r": rotation_curves(duration, 0, lean_degrees)}
    return {"format": "jage-clip", "version": 1, "name": name, "duration": duration, "sample_rate": RATE, "root_bone": "root",
            "settings": {"loop": False, "loop_pose": False, "cycle_offset": 0, "bake_rotation": False, "bake_height": False, "bake_xz": False, "speed": 1},
            "bones": [root, spine], "warp": warp}


def window(target, start, end, min_scale, max_scale, max_offset=0.1, **pin):
    w = {"target": target, "start": start, "end": end, "min_scale": min_scale, "max_scale": max_scale, "max_offset": max_offset, "max_turn": 45}
    w.update(pin)
    return w


LEAN = 90
# a step onto a 0.4 m top: the root onto the top 0.35 m past the edge
step = clip("Step", 0.7,
            lambda t: piecewise(t, [(0.0, 0.1, 0.0, 0.0), (0.1, 0.5, 0.0, 0.4), (0.5, 0.7, 0.4, 0.4)]),
            lambda t: piecewise(t, [(0.0, 0.1, 0.0, 0.1), (0.1, 0.5, 0.1, 0.85), (0.5, 0.7, 0.85, 1.05)]),
            lambda t: 0.0, lambda t: 0.0,
            [window("step", 0.1, 0.5, [0.5, 0.35, 0.3], [2, 1.7, 2])])

# a mantle authored for a 1.5 m ledge 0.5 m ahead: the reach to 0.6 m below the edge and 0.2 m before it, a hold with the left
# hand on the edge, the pull onto the top 0.1 m past it, a step in
mantle = clip("Mantle", 1.2,
              lambda t: piecewise(t, [(0.0, 0.1, 0.0, 0.0), (0.1, 0.45, 0.0, 0.9), (0.45, 0.6, 0.9, 0.9), (0.6, 0.85, 0.9, 1.5), (0.85, 1.2, 1.5, 1.5)]),
              lambda t: piecewise(t, [(0.0, 0.1, 0.0, 0.1), (0.1, 0.45, 0.1, 0.3), (0.45, 0.6, 0.3, 0.3), (0.6, 0.85, 0.3, 0.6), (0.85, 1.2, 0.6, 0.9)]),
              lambda t: 0.0,
              lambda t: piecewise(t, [(0.0, 0.2, 0.0, 0.0), (0.2, 0.45, 0.0, LEAN), (0.45, 0.6, LEAN, LEAN), (0.6, 0.95, LEAN, 0.0), (0.95, 1.2, 0.0, 0.0)]),
              [window("ledge_reach", 0.1, 0.45, [0.5, 0.0, 0.0], [2, 2.5, 3], 0.3),
               window("ledge", 0.45, 0.85, [0.5, 0.5, 0.5], [2, 2, 2], pin="LeftHand", pin_offset=[0.15, 0, -0.1], pin_start=0.45, pin_end=0.6, pin_blend=0.03)])

# a vault authored over a 1 m wall 0.3 m deep 0.5 m ahead: the plant 0.7 m below the near edge, over the top with the left hand
# on the edge while it holds, across, down to the ground 0.6 m past the far side turning 10 degrees
vault = clip("Vault", 1.1,
             lambda t: piecewise(t, [(0.0, 0.1, 0.0, 0.0), (0.1, 0.3, 0.0, 0.3), (0.3, 0.42, 0.3, 0.3), (0.42, 0.55, 0.3, 1.15), (0.55, 0.65, 1.15, 1.15), (0.65, 0.95, 1.15, 0.0), (0.95, 1.1, 0.0, 0.0)]),
             lambda t: piecewise(t, [(0.0, 0.1, 0.0, 0.1), (0.1, 0.3, 0.1, 0.3), (0.3, 0.42, 0.3, 0.3), (0.42, 0.55, 0.3, 0.65), (0.55, 0.65, 0.65, 0.95), (0.65, 0.95, 0.95, 1.4), (0.95, 1.1, 1.4, 1.6)]),
             lambda t: piecewise(t, [(0.0, 0.65, 0.0, 0.0), (0.65, 0.95, 0.0, 10.0), (0.95, 1.1, 10.0, 10.0)]),
             lambda t: piecewise(t, [(0.0, 0.1, 0.0, 0.0), (0.1, 0.3, 0.0, LEAN), (0.3, 0.42, LEAN, LEAN), (0.42, 0.7, LEAN, 0.0), (0.7, 1.1, 0.0, 0.0)]),
             [window("vault_plant", 0.1, 0.3, [0.5, 0.3, 0.0], [2, 2.5, 3], 0.3),
              window("vault_top", 0.3, 0.55, [0.5, 0.5, 0.5], [2, 2, 2], pin="LeftHand", pin_offset=[0.15, -0.15, -0.15], pin_start=0.3, pin_end=0.42, pin_blend=0.02),
              window("vault_land", 0.65, 0.95, [0.5, 0.3, 0.3], [2, 2.5, 2.5])])


def check():
    # the left hand's distance from the left shoulder over the pin's full weight: the arm reaches 0.5514 m
    worst = 0.0
    for c, y0, z0, start, end, edge in ((mantle, 0.9, 0.3, 0.45, 0.85, (0.15, 1.5, 0.5)), (vault, 0.3, 0.3, 0.3, 0.55, (0.15, 1.0, 0.5))):
        w = [x for x in c["warp"] if "pin" in x][0]
        y = lambda t: piecewise(t, [(start, end, 0, 1)])
        for k in range(round(w["pin_start"] * 300), round(w["pin_end"] * 300) + 1):
            t = k / 300
            if t < w["pin_start"] + w["pin_blend"] or t > w["pin_end"] - w["pin_blend"]:
                continue
            ry = _value(c, "root", "t", 1, t)
            rz = _value(c, "root", "t", 2, t)
            lean = 2 * math.asin(_value(c, "Spine", "r", 0, t))
            sh = (0.18, ry + 1.05 + 0.35 * math.cos(lean), rz + 0.35 * math.sin(lean))
            d = math.dist(sh, edge)
            worst = max(worst, d)
            print(f"{c['name']} t {t:.3f} shoulder-edge {d:.4f} m")
    print(f"worst {worst:.4f} m against 0.5514 m")


def _value(c, bone, kind, axis, t):
    keys = [b for b in c["bones"] if b["bone"] == bone][0][kind][axis]
    for a, b in zip(keys, keys[1:]):
        if a[0] <= t <= b[0]:
            u = (t - a[0]) / (b[0] - a[0])
            return a[1] + (b[1] - a[1]) * u
    return keys[-1][1]


if __name__ == "__main__":
    if "--check" in sys.argv:
        check()
        sys.exit(0)
    here = os.path.dirname(os.path.abspath(__file__))
    for c, f in ((step, "step.clip.json"), (mantle, "mantle.clip.json"), (vault, "vault.clip.json")):
        with open(os.path.join(here, f), "w", newline="\n") as out:
            json.dump(c, out, indent=1, sort_keys=False)
            out.write("\n")
