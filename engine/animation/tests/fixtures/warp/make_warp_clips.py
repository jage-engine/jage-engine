# Writes vault.clip.json and mantle.clip.json beside this file: root-motion test clips for motion warping (manual 32,
# "Motion warping"), made from closed-form paths, no third-party content. Run: python3 make_warp_clips.py
import json
import math
import os

RATE = 30


def smooth(u):
    u = min(1.0, max(0.0, u))
    return u * u * (3 - 2 * u)


def piecewise(t, segments):
    # segments: (t0, t1, v0, v1) with a smoothstep between v0 and v1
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


def clip(name, duration, x, y, z, yaw_degrees, warp):
    half = lambda t: math.radians(yaw_degrees(t)) / 2
    root = {
        "bone": "root",
        "t": [curve(duration, x), curve(duration, y), curve(duration, z)],
        "r": [curve(duration, lambda t: 0.0), curve(duration, lambda t: math.sin(half(t))), curve(duration, lambda t: 0.0), curve(duration, lambda t: math.cos(half(t)))],
    }
    return {"format": "jage-clip", "version": 1, "name": name, "duration": duration, "sample_rate": RATE, "root_bone": "root",
            "settings": {"loop": False, "loop_pose": False, "cycle_offset": 0, "bake_rotation": False, "bake_height": False, "bake_xz": False, "speed": 1},
            "bones": [root], "warp": warp}


# a mantle authored for a 1.5 m ledge: approach, the climb onto the edge (the window), a step onto the top
mantle = clip("Mantle", 1.2,
              lambda t: 0.0,
              lambda t: piecewise(t, [(0.0, 0.2, 0.0, 0.0), (0.2, 0.8, 0.0, 1.5), (0.8, 1.2, 1.5, 1.5)]),
              lambda t: piecewise(t, [(0.0, 0.2, 0.0, 0.3), (0.2, 0.8, 0.3, 0.6), (0.8, 1.2, 0.6, 1.0)]),
              lambda t: 0.0,
              [{"target": "ledge", "start": 0.2, "end": 0.8, "min_scale": [0.5, 0.4, 0.5], "max_scale": [2, 2, 2], "max_offset": 0.1, "max_turn": 45,
                "pin": "LeftHand", "pin_offset": [0.15, 0, -0.1], "pin_start": 0.25, "pin_end": 0.45, "pin_blend": 0.05}])

# a vault authored over a 1 m obstacle: onto the top (first window), across it, down to the ground turning 10 degrees (second window)
vault = clip("Vault", 1.0,
             lambda t: 0.0,
             lambda t: piecewise(t, [(0.0, 0.1, 0.0, 0.0), (0.1, 0.4, 0.0, 1.0), (0.4, 0.6, 1.0, 1.0), (0.6, 0.9, 1.0, 0.0), (0.9, 1.0, 0.0, 0.0)]),
             lambda t: piecewise(t, [(0.0, 0.1, 0.0, 0.3), (0.1, 0.4, 0.3, 0.8), (0.4, 0.6, 0.8, 1.3), (0.6, 0.9, 1.3, 2.0), (0.9, 1.0, 2.0, 2.2)]),
             lambda t: piecewise(t, [(0.0, 0.6, 0.0, 0.0), (0.6, 0.9, 0.0, 10.0), (0.9, 1.0, 10.0, 10.0)]),
             [{"target": "vault_top", "start": 0.1, "end": 0.4, "min_scale": [0.5, 0.5, 0.5], "max_scale": [2, 3, 2], "max_offset": 0.1, "max_turn": 45},
              {"target": "vault_land", "start": 0.6, "end": 0.9, "min_scale": [0.5, 0.5, 0.5], "max_scale": [2, 3, 2], "max_offset": 0.1, "max_turn": 45}])

here = os.path.dirname(os.path.abspath(__file__))
for c, f in ((mantle, "mantle.clip.json"), (vault, "vault.clip.json")):
    with open(os.path.join(here, f), "w", newline="\n") as out:
        json.dump(c, out, indent=1, sort_keys=False)
        out.write("\n")
