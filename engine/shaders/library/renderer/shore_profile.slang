// The shore field and the profile shared by water depth, colour and the ground's swash (manual 37).
module shore_profile;
import bindless;
import shader_clock;
#include "bindless_ops.slang"

// height, wavelength, speed and band; reach and foam; the look: how much the waves differ, the foam breaks up and the sheet drains in
// channels, 0 to 1 each, and the seconds the wet sand dries in (0: by the period); the share of the swell that reaches the place
public struct SurfParams { public float4 a; public float2 b; public float4 look; public float exposure; };
// the look from its code (surf_look_code in water_material.hpp): six bits each, the seconds in quarters
// source: own, manual 37 "Shore surf"
public float4 surf_look(uint code) {
    return float4(float(code & 63u) / 63.0, float((code >> 6u) & 63u) / 63.0, float((code >> 12u) & 63u) / 63.0, float((code >> 18u) & 63u) * 0.25);
}

// Sand dries and stranded lace fades in place.
static const float kSandSheen = 1.0;
static const float kFoamDrift = 0.2;
// the share of a period the swash runs up and draws back in
static const float kSurfSwash = 0.9;
// the share of a wavelength the front takes at the waterline
public static const float kContactWidth = 0.08;
// a crest's foam takes the next crest's place in the tile where it is thinnest, this share of a period before the crest
public static const float kLaceTurn = 0.32;
// the shore field's distance where no still-water line is in reach (water_shore.slang)
public static const float kShoreFar = 4096.0;

// the along-shore phase offset in cycles: neighbouring stretches of a beach break out of step
// source: own, manual 37 "Shore surf"
public float surf_alongshore(float2 world_xz, ClockCycles clock, float variation) {
    float along = 0.25 * sin(dot(world_xz, float2(0.0181, 0.0102))) + 0.12 * sin(dot(world_xz, float2(-0.0143, 0.0322)) + 1.3);
    // two trains that cross and bend the crests; their slow turn closes over eight periods, the clock's whole cycles modulo 8
    float turn = (float(clock.whole & 7u) + clock.fraction) * 0.7853981634;
    return along + variation * (0.119 * sin(dot(world_xz, float2(0.231, 0.078)) + turn) + 0.052 * sin(dot(world_xz, float2(-0.419, 0.197)) - 2.0 * turn));
}

// The wave train's phase `travel` periods before the still-water line: the waves come in sets, early and late in turns that close
// over eight periods; its rate per period stays over 0.61, so no crest catches the one before it
public float surf_phase(ClockCycles clock, float alongshore, float travel, float variation) {
    // source: own, manual 37 "Shore surf"
    float t = clock.fraction + alongshore + travel;
    float a = (float(clock.whole & 7u) + t) * 0.7853981634;
    return t + variation * (0.21 * sin(a) + 0.09 * sin(3.0 * a + 0.6));
}
// source: own, manual 37 "Shore surf"
public float surf_rate(ClockCycles clock, float alongshore, float travel, float variation) {
    float a = (float(clock.whole & 7u) + clock.fraction + alongshore + travel) * 0.7853981634;
    return 1.0 + variation * 0.7853981634 * (0.21 * cos(a) + 0.27 * cos(3.0 * a + 0.6));
}

// Travel in periods from the still-water line, from the sheet to the offshore train.
// the launch speed matches a sheet reaching three quarters of its maximum run
float surf_launch(SurfParams p) { return clamp(kSurfSwash * p.a.y / max(3.0 * p.b.x, 0.001), 0.75, 3.0); }  // source: own, manual 37 "Shore surf"
// source: own, manual 37 "Shore surf"
public float surf_travel(SurfParams p, float s) {
    float band = p.a.w, lambda = p.a.y;
    if (s >= band) return (s + band) / lambda;
    float start = surf_launch(p), u = s / band;
    // The roller's midpoint reaches the bank before the crest. Align it with the sheet.
    return (s * (start + u * (5.0 - 2.0 * start + u * (start - 3.0))) - 0.075 * lambda * (1.0 - u) * (1.0 - u) * (1.0 + 2.0 * u)) / lambda;
}
// its derivative in periods per metre
// source: own, manual 37 "Shore surf"
float surf_travel_rate(SurfParams p, float s) {
    float band = p.a.w, lambda = p.a.y;
    if (s >= band) return 1.0 / lambda;
    float start = surf_launch(p), u = s / band;
    return (start + u * (2.0 * (5.0 - 2.0 * start) + 3.0 * u * (start - 3.0)) + 6.0 * 0.075 * lambda * u * (1.0 - u) / band) / lambda;
}

// source: reed2013, own, manual 37 "Shore surf"
public float surf_hash(uint n) {
    n = (n ^ 61u) ^ (n >> 16u);
    n *= 9u;
    n = n ^ (n >> 4u);
    n *= 0x27d4eb2du;
    n = n ^ (n >> 15u);
    return float(n & 0xFFFFu) / 65535.0;
}

// a wave's height as a share of the set's highest
// source: own, manual 37 "Shore surf"
public float surf_energy(uint crest, float variation) { return 1.0 - variation * (0.36 - 0.36 * surf_hash(crest + 91u)); }

// value noise of a seed
// source: gonzalez2015, teschner2003, own, manual 37 "Shore surf"
public float surf_noise(float2 q, uint seed) {
    float2 i = floor(q), f = frac(q);
    f = f * f * (3.0 - 2.0 * f);
    uint2 c = uint2(int2(i) + int2(32768, 32768));
    uint s = seed * 83492791u;
    float a = surf_hash((c.x * 73856093u) ^ (c.y * 19349663u) ^ s), b = surf_hash(((c.x + 1u) * 73856093u) ^ (c.y * 19349663u) ^ s);
    float d = surf_hash((c.x * 73856093u) ^ ((c.y + 1u) * 19349663u) ^ s), e = surf_hash(((c.x + 1u) * 73856093u) ^ ((c.y + 1u) * 19349663u) ^ s);
    return lerp(lerp(a, b, f.x), lerp(d, e, f.x), f.y);
}

// the swash's reach of wave `n` at a point: each wave runs its own way, and along the shore the reach varies over some 20 m
// source: own, manual 37 "Shore surf"
public float surf_reach(SurfParams p, uint n, float2 world_xz) {
    float2 o = float2(surf_hash(n * 2u + 1u), surf_hash(n * 2u + 2u)) * 64.0;
    return p.b.x * (0.5 + 0.5 * surf_noise(world_xz / 20.0 + o, n));
}

// The shore field at a point relative to the render origin: the ground's height over the level, metres from the still-water line
// (up the beach positive, offshore negative), the share inside the field away from its border, the way up the beach, the swell's share.
public struct ShoreField { public float height; public float distance; public float inside; public float2 up; public float drain; public float exposure; };
// `field` holds the field's index and in its upper half the exposure map's (0: all of the swell everywhere)
// source: own, manual 37 "Shore surf"
public ShoreField shore_field_at(uint field, float4 rect, float2 xz) {
    ShoreField f;
    f.height = 0.0;
    f.distance = kShoreFar;
    f.inside = 0.0;
    f.drain = 0.0;
    f.up = float2(0.0, 0.0);
    f.exposure = 1.0;
    uint exposures = field >> 16u;
    field &= 0xFFFFu;
    // the four cells around the point, read whole: a far cell takes no weight, and the point fades out where far cells hold the most
    int n = int(round(1.0 / max(rect.z * rect.w, 1e-6)));
    float2 q = (xz - rect.xy) / rect.w - 0.5;
    float2 lo = floor(q), t = q - lo;
    if (any(lo < -1.0) || any(lo > float(n))) return f;
    int2 b = int2(lo), last = int2(n - 1, n - 1);
    float4 c00 = bindless_load(field, int3(clamp(b, int2(0, 0), last), 0)), c10 = bindless_load(field, int3(clamp(b + int2(1, 0), int2(0, 0), last), 0));
    float4 c01 = bindless_load(field, int3(clamp(b + int2(0, 1), int2(0, 0), last), 0)), c11 = bindless_load(field, int3(clamp(b + int2(1, 1), int2(0, 0), last), 0));
    float4 w = float4((1.0 - t.x) * (1.0 - t.y), t.x * (1.0 - t.y), (1.0 - t.x) * t.y, t.x * t.y);
    float4 near = select(abs(float4(c00.y, c10.y, c01.y, c11.y)) < 0.5 * kShoreFar, float4(1.0), float4(0.0));
    float4 offshore = float4(c00.y, c10.y, c01.y, c11.y);
    float4 direction2 = float4(dot(c00.zw, c00.zw), dot(c10.zw, c10.zw), dot(c01.zw, c01.zw), dot(c11.zw, c11.zw));
    near *= select((offshore < 0.0) & (direction2 < 1e-4), float4(0.0), float4(1.0));
    float held = dot(w, near);
    if (held < 1e-3) return f;
    float4 v = (c00 * w.x * near.x + c10 * w.y * near.y + c01 * w.z * near.z + c11 * w.w * near.w) / held;
    f.height = v.x;
    f.distance = v.y;
    float2 e = min(q + 0.5, float(n) - 0.5 - q) / float(n);
    f.inside = smoothstep(0.0, 0.08, min(e.x, e.y)) * smoothstep(0.5, 0.9, held);
    // the field's own way up the beach, blended: smooth across the cells where a gradient of the blended distance would turn at each edge
    f.drain = smoothstep(0.3, 0.96, length(v.zw));
    f.up = dot(v.zw, v.zw) > 1e-8 ? normalize(v.zw) : float2(0.0, 0.0);
    if (exposures != 0u) {
        float2 upper = float2(bindless_load(exposures, int3(clamp(b, int2(0, 0), last), 0)).r, bindless_load(exposures, int3(clamp(b + int2(1, 0), int2(0, 0), last), 0)).r);
        float2 lower = float2(bindless_load(exposures, int3(clamp(b + int2(0, 1), int2(0, 0), last), 0)).r, bindless_load(exposures, int3(clamp(b + int2(1, 1), int2(0, 0), last), 0)).r);
        f.exposure = saturate(dot(w, float4(upper, lower)));
    }
    return f;
}

// the share of a wave the front takes `s` metres offshore: it steepens as the water shoals
// source: own, manual 37 "Shore surf"
float surf_front(SurfParams p, float s) { return lerp(kContactWidth, 0.45, saturate(s / (2.0 * p.a.w))); }
// each wave its own height, handed over in the trough; along its crest it swells and falls
// source: own, manual 37 "Shore surf"
float surf_strength(SurfParams p, uint wave, float u, float alongshore) {
    return lerp(surf_energy(wave, p.look.x), surf_energy(wave + 1u, p.look.x), smoothstep(0.3, 0.64, u)) * (1.0 - p.look.x * (0.12 - 0.12 * sin(18.0 * alongshore)));
}
// Inside the band each crest breaks: a frothing roller on its face, behind it whitewater that thins to lace; broken along the crest.
// source: own, manual 37 "Shore surf"
float surf_whitewater(SurfParams p, float s, float u, float w, uint crest, float strength, float alongshore) {
    float inside = 1.0 - smoothstep(0.6 * p.a.w, p.a.w, s);
    float roller = smoothstep(1.0 - w - 0.05, 1.0 - 0.25 * w, u);
    float broken = 1.0 - p.look.y * (0.22 - 0.22 * sin(21.0 * alongshore + 1.7 * float(crest & 15u)));
    return p.b.y * p.exposure * inside * broken * smoothstep(0.42, 0.88, strength) * max(lerp(0.9, 0.85, p.look.y) * roller, lerp(0.7, 0.85, p.look.y) * exp(-lerp(3.0, 4.8, p.look.y) * u));
}
// surf_water's foam alone, for the ground under the band's edge
// source: own, manual 37 "Shore surf"
public float surf_water_foam(SurfParams p, float s, ClockCycles shore, float alongshore) {
    float t = surf_phase(shore, alongshore, surf_travel(p, s), p.look.x), k0 = floor(t), u = t - k0;
    uint wave = shore.whole + uint(int(k0));
    return surf_whitewater(p, s, u, surf_front(p, s), u >= 1.0 - kLaceTurn ? wave + 1u : wave, surf_strength(p, wave, u, alongshore), alongshore);
}

public struct SurfWater {
    public float slope;
    public float foam;
    public uint crest;
    public float next;
    public float height;
    public float age;
    public float over;   // metres above the trough
    public float below;  // metres below the crest
    public float thick;  // metres between the two faces at this height
};
// source: grimshaw2013, own, manual 37 "Shore surf"
public SurfWater surf_water(SurfParams p, float s, ClockCycles shore, float alongshore) {
    SurfWater o;
    float band = p.a.w, lambda = p.a.y;
    s = max(s, 0.0);
    float travel = surf_travel(p, s);
    float phase = surf_phase(shore, alongshore, travel, p.look.x);
    float k0 = floor(phase), u = phase - k0;
    uint wave = shore.whole + uint(int(k0));
    bool turned = u >= 1.0 - kLaceTurn;
    o.crest = turned ? wave + 1u : wave;
    o.next = turned ? 0.0 : smoothstep(0.48, 1.0 - kLaceTurn, u);
    o.age = turned ? u - 1.0 : u;
    float w = surf_front(p, s);
    float front = saturate((u - (1.0 - w)) / w), back = saturate(u / (1.0 - w));
    float profile = u >= 1.0 - w ? front * front * (3.0 - 2.0 * front) : 1.0 - back * back * (3.0 - 2.0 * back);
    float dprofile = u >= 1.0 - w ? 6.0 * front * (1.0 - front) / w : -6.0 * back * (1.0 - back) / (1.0 - w);
    // offshore it fades in over two wavelengths, rises by Green's law to the band, and decays to the bore inside it
    float amplitude = p.a.x * (1.0 - smoothstep(band + lambda, band + 3.0 * lambda, s)) * (s >= band ? sqrt(sqrt(band / s)) : 0.4 + 0.6 * sqrt(s / band));
    float strength = surf_strength(p, wave, u, alongshore);
    amplitude *= strength * p.exposure;
    o.height = amplitude * (profile - 0.35);
    float rate = surf_rate(shore, alongshore, travel, p.look.x) * surf_travel_rate(p, s);
    o.slope = amplitude * dprofile * rate;
    // The two faces stretch the same curve to w and 1 - w of a period.
    o.over = amplitude * profile;
    o.below = amplitude * (1.0 - profile);
    o.thick = (u >= 1.0 - w ? 1.0 - front : back) / max(rate, 1e-6);
    o.foam = surf_whitewater(p, s, u, w, o.crest, strength, alongshore);
    return o;
}

// The swash `d` metres up the beach: the sheet, its depth as a share, its foam's density, drift in metres and streaks' length, the
// stranded foam's density and the wave that left it, the wet sand and its sheen; `patch` 0 to 1 shapes the front's lobes and the foam
public struct SurfShore { public float sheet; public float depth; public float foam; public float carry; public float streak; public float stranded; public uint wave; public float wet; public float sheen; };
// source: own, manual 37 "Shore surf"
public SurfShore surf_shore(SurfParams p, float d, float rise, float drain, float shallow, float2 world_xz, ClockCycles shore, float alongshore, bool memory, float footprint, float patch) {
    SurfShore o;
    float period = p.a.y / p.a.z;
    // the sheet starts at the steepest part of the wave's front; what it leaves inherits the wave
    float t = surf_phase(shore, alongshore, 0.0, p.look.x) + 0.5 * kContactWidth * p.look.x;
    float k0 = floor(t), a = t - k0;
    uint n = shore.whole + uint(int(k0));
    // the sheet's front is sharp, as wide as the pixel at least; what a wave leaves ends softly at its reach
    float edge = max(0.03, 0.75 * footprint), soft = 0.1 + 0.015 * p.b.x;
    // the ground under the still water is wet, and under a film where it lies shallow (`shallow`, by its depth)
    float under = 1.0 - smoothstep(-soft, soft, d);
    o.sheet = under * shallow;
    o.depth = o.sheet;
    o.foam = 0.0;
    o.carry = 0.0;
    o.streak = 0.0;
    o.stranded = 0.0;
    o.wave = n;
    o.wet = under;
    // the swash's own foam lies up the beach; under the still water the band's whitewater takes over
    float ashore = smoothstep(-2.0 * soft, 0.0, d);
    // the front's lobes: the way up the beach is up to 0.2 m longer where the front hangs back; in channels they grow with the way
    // The local mesh resolves slopes smaller than a field cell.
    float travel = d > 0.0 ? max(d, rise * (p.b.x / max(2.0 * p.a.x, 1.0))) : d;
    float dw = travel + lerp(0.2 * patch * saturate(travel), 0.65 * (patch - 0.5) * saturate(0.5 * travel), p.look.z);
    // A fixed band on the ground, independent of the wave number and clock.
    o.sheen = memory ? kSandSheen * (1.0 - smoothstep(0.03, 0.45, dw / max(p.b.x * p.exposure, 1e-3))) : 0.0;
    float soak = min(0.14, 0.6 / (period * kSurfSwash));
    float dry = p.look.w > 0.0 ? p.look.w : min(4.0, 0.22 * period);
    float lace_life = clamp(0.2 * period, 1.2, 4.0);
    // the foam lies in patches: thick where the front leads
    float thick = 1.3 - 0.8 * patch;
    // this wave and the two before it: the current sheet, then what each left on the sand
    for (uint k = 0u; k < 3u; ++k) {
        uint m = n - k;
        // `x` runs to 0.5 at the highest reach and to 1 at the end; in channels each wave crests early and drains at its own pace
        float channel = surf_noise(world_xz * 0.19, m + 137u);
        float span = kSurfSwash + p.look.z * (channel - 0.5) * 0.18, peak = lerp(0.5, lerp(0.32, 0.46, channel), p.look.z);
        float age = (a + float(k)) / span;
        float x = age < peak ? 0.5 * age / peak : 0.5 + 0.5 * (age - peak) / (1.0 - peak);
        float reach = surf_reach(p, m, world_xz) * sqrt(surf_energy(m, p.look.x)) * p.exposure;
        float fade = (k == 2u ? 1.0 - a : 1.0) * (1.0 - smoothstep(reach - 3.0 * soft, reach + soft, dw));
        float lower = reach / 3.0;
        float band = max(edge, 0.035 * reach);
        float mobile = drain * smoothstep(-band, band, lower - dw);
        float leave = lerp(0.5, 0.6 + 0.4 * sqrt(saturate(1.0 - dw / max(lower, 1e-3))), mobile);
        if (x < 1.0) {
            float up = min(x, 0.5), ebb = saturate((x - 0.6) / 0.4);
            float front = reach * 4.0 * up * (1.0 - up);
            float retreat = lower * ebb * ebb;
            float over = front - dw, returning = lower - retreat - dw;
            // Lose the upper sheet in place. Only the connected lower third can flow out.
            float absorb = smoothstep(0.5, 0.5 + soak, x);
            float feather = edge + p.look.z * lerp(0.06, 0.42, smoothstep(0.46, 0.95, x)) * thick;
            float incoming = smoothstep(-feather, feather, over) * (1.0 - absorb) * shallow;
            float outgoing = smoothstep(-band, band, returning) * drain * absorb * shallow;
            float sheet = incoming + outgoing;
            o.sheet = max(o.sheet, sheet);
            float depth = incoming * saturate(over / max(0.3 * reach, 0.1)) + outgoing * saturate(returning / max(0.3 * lower, 0.1));
            o.depth = max(o.depth, depth);
            float rush = 1.0 - smoothstep(0.3, 0.55, x);
            float behind = max(over, 0.0);
            float width = (0.3 + 0.07 * reach) * thick;
            float rim = exp(-behind / width);
            float trail = thick * (1.0 - x) * exp(-behind / (0.5 * reach + 0.5));
            rim *= lerp(lerp(0.45, 0.22, p.look.y), lerp(1.25, 1.03, p.look.y), rush) * lerp(1.0, thick, p.look.y);
            float foam = incoming * max(rim, lerp(0.6, 0.68, p.look.y) * trail) * saturate(0.35 + behind / 0.1);
            float lace = 0.25 * exp(-max(returning, 0.0) / (0.4 * width)) + 0.1 * trail;
            o.foam = ashore * (foam + outgoing * lace);
            o.carry = kFoamDrift * (front - mobile * retreat);
            o.streak = 0.1 * outgoing;
        }
        if (x >= 0.5 && d > 0.0) {
            float since = max(age - lerp(peak, 1.0, 2.0 * leave - 1.0), 0.0) * span * period;
            float mark = (k == 2u ? 1.0 - a : 1.0) * (1.0 - smoothstep(reach - edge, reach + edge, dw)) * exp(-max(reach - dw, 0.0) / 0.2);
            float left = max(0.14 * thick * fade, mark * lerp(0.8, 0.32 * thick, p.look.y)) * exp(-since / lace_life);
            if (left > o.stranded) { o.stranded = left; o.wave = m; }
            if (memory) {
                o.wet = max(o.wet, fade * exp(-since / dry));
            }
        }
    }
    o.wet = max(o.wet, o.sheet);
    o.foam *= p.b.y * p.exposure;
    o.stranded *= p.b.y * p.exposure * (1.0 - o.sheet);
    return o;
}

// A surf lake's second UV holds its signed scales. Redistribute the interior rows in the lake's axes, keeping the perimeter fixed.
// source: own, manual 37 "The ocean grid and lakes"
public void surf_grid(inout float3 world, inout float2 uv, float2 scales, float2 extent, float2 axis, float2 camera) {
    if (scales.x >= 0.0 || scales.y <= 0.0 || any(extent <= 0.0) || dot(axis, axis) <= 1e-8) return;
    float2 tx = normalize(axis), tz = float2(-tx.y, tx.x);
    float2 scale = abs(scales), radius = extent * scale;
    float2 delta = camera - world.xz;
    float2 eye = uv * scale + float2(dot(delta, tx), dot(delta, tz));
    float2 limit = max(radius - 12.0, 0.0);
    float2 focus = clamp(eye, -limit, limit);
    float2 t = saturate(abs(uv) / extent);
    float2 span = radius - sign(uv) * focus;
    float2 mapped = focus + sign(uv) * span * t / lerp(max(1.0, span / 24.0), 1.0, t);
    float2 step = select(t >= 1.0, float2(0.0), mapped - uv * scale);
    world.xz += tx * step.x + tz * step.y;
    uv += step / scale;
}

// A step in x and z in the wave phase frame, `phase` its turn by rows, and one of that frame back in the scene's axes
// Basis change and its transpose (source: own, manual 37 "Shore surf")
public float2 surf_turned(float4 phase, float2 xz) { return float2(dot(phase.xy, xz), dot(phase.zw, xz)); }
// Basis change and its transpose (source: own, manual 37 "Shore surf")
public float2 surf_turned_back(float4 phase, float2 v) { return phase.xy * v.x + phase.zw * v.y; }

// Both vertex passes read the same retained field as the sand, even before this view's opaque depth exists.
// source: own, manual 37 "Shore surf"
public float surf_lift(uint field, float4 rect, float level, float4 wave, float reach, uint look, float4 time, float2 xz, float4 phase, float2 place, float2 camera) {
    if (field == 0u || wave.x <= 0.0 || abs(level) >= 0.05) return 0.0;
    float weight = 1.0 - smoothstep(36.0, 84.0, length(xz - camera));
    if (weight <= 0.0) return 0.0;
    ShoreField f = shore_field_at(field, rect, xz);
    if (f.inside <= 0.0 || f.exposure <= 0.0 || -f.distance >= wave.w + 3.0 * wave.y || f.distance > reach) return 0.0;
    float high = wave.x * f.exposure;
    SurfParams p;
    p.a = wave;
    p.b = float2(reach, 0.0);
    p.look = surf_look(look);
    p.exposure = f.exposure;
    ClockCycles clock = clock_cycles(time, wave.z / wave.y);
    float2 absolute = surf_turned(phase, xz) + place;
    float along = surf_alongshore(absolute, clock, p.look.x);
    float lift = surf_water(p, -f.distance, clock, along).height;
    // in channels the bore runs to the line and up the sand under the sheet, never before it
    float width = min(lerp(1.5, 1.0, p.look.z), 0.25 * wave.w), from = -lerp(1.0, 0.3, p.look.z) * width;
    if (f.distance > from) {
        float run = 0.0;
        if (reach > 0.0 && f.height < high) {
            SurfShore sheet = surf_shore(p, f.distance, f.height, f.drain, 1.0, absolute, clock, along, false, rect.w, surf_noise(absolute * 0.45, 5u));
            float cap = 1.0 - smoothstep(0.65 * high, high, f.height);
            float bore = p.look.z * max(0.0, lift) * sheet.sheet * (1.0 - smoothstep(0.0, width, f.distance));
            run = (max(0.0, f.height) * sheet.sheet + max(bore, lerp(0.12, 0.17, p.look.z) * high * sheet.depth)) * cap;
        }
        lift = lerp(lift, run, smoothstep(from, 0.15 * p.look.z * width, f.distance));
    }
    return weight * f.inside * lift;
}
