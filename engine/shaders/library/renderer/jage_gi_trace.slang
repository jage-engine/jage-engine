import jage_gi_geometry;
import bindless;
import bindless_volume;
#include "bindless_ops.slang"
#include "jage_gi_common.slang"
#include "scene_clipmap_common.slang"
#define JAGE_CLIPMAP_BOXES 1
#define JAGE_CLIPMAP_HIT 1
#include "scene_clipmap_march.slang"

Texture2D<float> gDepth;
Texture2D<float4> gNormals;
StructuredBuffer<float> gDepthPyramid;
JAGE_RGBA WTexture2D<float4> gOut;
JAGE_RGBA WTexture2D<float4> gGuide;
groupshared float4 gFound[64];  // the point each ray reached, w the luminance it brought

// source: duff2017
float3 to_frame(float3 n, float3 d) {
    float signZ = n.z >= 0 ? 1.0 : -1.0;
    float a = -1.0 / (signZ + n.z);
    float b = n.x * n.y * a;
    float3 tangent = float3(1 + signZ * n.x * n.x * a, signZ * b, -signZ * n.x);
    float3 bitangent = float3(b, signZ + n.y * n.y * a, -n.y);
    return tangent * d.x + bitangent * d.y + n * d.z;
}
// `u.y` as a turn: a sixteenth from the CPU's table, the rest by the half-angle form, so no device's sine is asked
// source: dlmf, own, manual 15 "Reading a frame"
float2 turn(float u) {
    float2 r = gParams.rotations[uint(u * 16.0) & 15u].xy;
    float half = frac(u * 16.0) * 0.19634954;
    float t = half + half * half * half / 3.0;
    float2 s = float2(1.0 - t * t, 2.0 * t) / (1.0 + t * t);
    return float2(r.x * s.x - r.y * s.y, r.y * s.x + r.x * s.y);
}
// cos^power about the axis; power 1 is the cosine distribution
// source: chuang2006, own, manual 15 "Reading a frame"
float3 around(float3 axis, float power, float2 u) {
    float z = pow(1.0 - u.x, 1.0 / (power + 1.0));
    return to_frame(axis, float3(turn(u.y) * sqrt(max(0.0, 1.0 - z * z)), z));
}

// the direction most of the cells' bounce light comes from at a receiver, w its share of the rays
// source: own, manual 15 "Reading a frame"
float4 light_guide(float3 p, float3 n, float3 jitter) {
    p += gParams.anchor.xyz;
    for (uint level = 0; level < gFrame.dims.z; ++level) {
        float4 place = gFrame.level[level].place;
        int3 cell = floor_div2(int3(floor((p + (n + jitter) * place.w - place.xyz) / place.w)));
        if (any(cell < gFrame.valid_lo[level].xyz) || any(cell >= gFrame.valid_hi[level].xyz) || !cell_lit(level, cell)) continue;
        float4 d = march_float(gFrame.light.z, level, cell);
        if (d.a < 0.5) continue;
        float3 g = d.xyz * 2.0 - 1.0;
        float share = length(g);
        if (share < 0.05) return float4(n, 0);
        g /= share;
        g = normalize(g + n * max(0.0, 0.15 - dot(g, n)));
        return float4(g, 0.6 * saturate(1.5 * share));
    }
    return float4(n, 0);
}
static const float kGuidePower = 15.0;
// the hemisphere's share of the sky where no level holds a point
// source: own, manual 15 "Scene clipmap"
float past_levels(float3 dir) { return saturate(0.56 + 0.66 * dir.y); }

static uint tLevels;  // gFrame.dims.z, read by every lane first: Mesa's lavapipe keeps the frame's address from its first read, null in a lane that was off then

// The light that comes along `dir` through a voxel in the open. A cell no trace came to yet leaves it to the coarser level's.
// source: rohat2012, own, manual 15 "Scene clipmap"
float3 field(uint level, int3 voxel, float3 dir) {
    int3 cell = floor_div2(voxel);
    float4 v = march_float(gFrame.tex.y, level, cell);
    if (v.x < -0.5 && gFrame.valid_lo[level].w != 0) {
        uint reach = march_reach(level, cell);
        if ((reach & (1u << 31u)) == 0u || (reach & (1u << 29u)) != 0u) return 0.0;
        for (uint l = level + 1u; l < gFrame.dims.z && v.x < -0.5; ++l) {
            voxel = floor_div2(gFrame.level[l - 1u].origin.xyz + voxel) - gFrame.level[l].origin.xyz;
            level = l;
            cell = floor_div2(voxel);
            if (cell_traced(level, cell) && sdf_at(level, voxel) != 0u && same_side(level, voxel, march_reach(level, cell))) v = march_float(gFrame.tex.y, level, cell);
        }
        if (v.x < -0.5) return sky_radiance(dir) * past_levels(dir);
    }
    float3 sky = sky_radiance(dir) * saturate(0.282095 * v.x + 0.488603 * dot(v.yzw, dir));
    if (!cell_lit(level, cell)) return sky;
    float4 d = march_float(gFrame.light.z, level, cell);
    if (d.a < 0.5) return sky;
    float3 m = march_float(gFrame.tex.w, level, cell).rgb;
    return sky + m * max(0.0, 1.0 + 3.0 * dot(d.xyz * 2.0 - 1.0, dir));
}

// source: own, manual 15 "Scene clipmap"
float3 world_ray(float3 p, float3 normal, float3 dir, float3 last, out float outcome, out float3 at) {
    at = p + dir * 1000.0;
    p += gParams.anchor.xyz;
    last += gParams.anchor.xyz;
    float3 past = sky_radiance(dir);
    // a receiver no level holds yet takes the hemisphere the surfaces take there
    if (gFrame.fog_layer.w > 0.0) past *= lerp(1.0, past_levels(dir), gFrame.fog_layer.w);
    uint unresolved = tLevels;
    int3 voxel = 0;
    for (uint level = 0; level < gFrame.dims.z; ++level) {
        float4 place = gFrame.level[level].place;
        int3 lo = gFrame.valid_lo[level].xyz * 2;
        int3 hi = gFrame.valid_hi[level].xyz * 2;
        int3 start = int3(floor((last - place.xyz) / place.w));
        if (any(start < lo) || any(start >= hi)) continue;
        float3 from = last;
        bool free = false;
        for (int j = 0; j < 8; ++j) {
            from = jage_gi_start(p, normal, dir, last, place.w, j);
            start = int3(floor((from - place.xyz) / place.w));
            if (all(start >= lo) && all(start < hi) && sdf_at(level, start) != 0u) { free = true; break; }
        }
        if (!free) {
            unresolved = level;
            voxel = clamp(start, lo, hi - 1);
            break;
        }
        float cleared;
        int3 step = int3(round(dir * (1024.0 / max(max(abs(dir.x), abs(dir.y)), abs(dir.z)))));
        const int steps = gParams.grid.x == 2u ? 48 : 24;
        ClipmapHit hit = march_budget(level, start, step, -1.0, true, steps, steps, true, cleared);
        uint nearest;
        float3 face;
        float box = box_before(from, dir, jage_gi_box_limit(hit.metres, cleared), 0.0, nearest, face);
        if (box >= 0) {
            outcome = 1.0;
            at = from + dir * box - gParams.anchor.xyz;
            return box_radiance(nearest, from + dir * box, face);
        }
        if (hit.metres >= 0.0) {
            outcome = 1.0;
            at = from + dir * hit.metres - gParams.anchor.xyz;
            return clipmap_hit_radiance(hit, dir, true);
        }
        if (hit.metres == kMarchUnresolved) {
            unresolved = hit.level;
            voxel = hit.free;
            break;
        }
        past = sky_radiance(dir);
        break;
    }
    if (unresolved < gFrame.dims.z) {
        outcome = 3.0;
        return field(unresolved, voxel, dir);
    }
    outcome = 2.0;
    return past;
}

// source: own, manual 15 "Reading a frame"
bool lit_hit(int2 px, float3 dir, float3 last, float3 origin, out float3 value, out float3 at) {
    value = 0;
    float3 n = gNormals.Load(int3(px, 0)).xyz;
    float z = gDepth.Load(int3(px, 0));
    float3 p = receiver(px, z);
    at = p;
    if (gParams.grid.y == 0u || !jage_gi_front(n, dir, origin - p, last - p, z, 2.0 * (gParams.trace.z > 0.5 ? 1.0 : z) / (float(gParams.size.y) * gParams.projection.y))) return false;
    float4 clip = mul(gParams.previous, float4(p, 1));
    float2 uv = to_uv(clip);
    if (clip.w <= 0 || any(uv < 0) || any(uv >= 1)) return false;
    int2 pixel = int2(uv * float2(gParams.size.xy));
    float4 lit = bindless_load(gParams.lit.x, int3(pixel >> 1, 0));
    float prevZ = gParams.trace.z > 0.5 ? z : clip.w;
    if (lit.a == 0 || abs(lit.a * gParams.exposure.z - prevZ) > max(0.02, 0.02 * prevZ)) return false;
    float footprint = 0.0625 * length(origin - p) * float(gParams.size.y) * gParams.projection.y / max(0.001, z);
    uint mip = min(uint(max(0.0, log2(max(1.0, footprint)))), gParams.grid.x == 2u ? 3u : 2u);
    if (mip > 0u) {
        int3 coord = int3(pixel >> int(1u + mip), 0);
        float4 blurred;
        if (mip == 1u) blurred = bindless_load(gParams.lit.y, coord);
        else if (mip == 2u) blurred = bindless_load(gParams.lit.z, coord);
        else blurred = bindless_load(gParams.lit.w, coord);
        if (blurred.a > 0) lit = blurred;
    }
    value = lit.rgb / max(gParams.exposure.y, 1e-6);
    return true;
}

// source: lee2021, own, manual 15 "Reading a frame"
float3 trace_ray(float3 p, float3 n, float3 dir, float z, out float outcome, out float3 hit) {
    float3 forward = mul(gParams.world, float4(0, 0, -1, 0)).xyz;
    float texel = 2.0 * (gParams.trace.z > 0.5 ? 1.0 : z) / (float(gParams.size.y) * gParams.projection.y);
    float3 begin = p + n * max(max(0.002, 0.0015 * z), 1.5 * texel);
    float z0 = dot(begin - gParams.eye.xyz, forward);
    float dz = dot(dir, forward);
    float distance = gParams.trace.x;
    if (dz < 0) distance = clamp((gParams.anchor.w - z0) / dz, 0.0, distance);
    float3 end = begin + dir * distance;
    float4 c0 = mul(gParams.view_projection, float4(begin, 1));
    float4 c1 = mul(gParams.view_projection, float4(end, 1));
    float2 size = float2(gParams.size.xy);
    float2 pixel = to_uv(c0) * size;
    float2 delta = to_uv(c1) * size - pixel;
    // cut at the screen's edge: a segment to the near plane spans more pixels than a float can step over
    float2 room = (select(delta > 0.0, size, float2(0.0)) - pixel) / select(abs(delta) > 1e-6, delta, float2(1e-6));
    float inside = min(room.x, room.y);
    if (inside < 1.0) {
        distance *= max(0.0, inside) * c0.w / max(1e-6, lerp(c1.w, c0.w, inside));
        end = begin + dir * distance;
        c1 = mul(gParams.view_projection, float4(end, 1));
        delta = to_uv(c1) * size - pixel;
    }
    float extent = max(max(abs(delta.x), abs(delta.y)), 0.001);
    float2 inv = 1.0 / select(abs(delta) > 1e-6, delta, float2(1e-6));
    float a = float(gParams.grid.x) / extent;
    uint level = gParams.grid.x == 2u ? 1u : 2u;
    uint limit = gParams.grid.x == 2u ? 48u : 32u;
    float3 last = p;
    for (uint i = 0; i < limit && a < 1.0; ++i) {
        float2 at = pixel + delta * a;
        if (any(at < 0) || any(at >= size)) break;
        float tile = float(1u << level);
        float2 edge = (floor(at / tile) + step(float2(0), delta)) * tile;
        float2 t = (edge - pixel) * inv;
        float b = min(1.0, max(a, min(t.x, t.y)) + 0.002 / extent);
        float ta = a * c0.w / max(1e-6, lerp(c1.w, c0.w, a));
        float tb = b * c0.w / max(1e-6, lerp(c1.w, c0.w, b));
        float za = z0 + ta * distance * dz;
        float zb = z0 + tb * distance * dz;
        uint2 cell = pyramid_cell(gParams.pyramid, level, int2(at));
        float d = gDepthPyramid[pyramid_min_index(gParams.pyramid, level, cell)];
        if (max(za, zb) < d) {
            last = lerp(begin, end, tb);
            a = b;
            level = min(min(level + 1u, 6u), pyramid_levels(gParams.pyramid) - 1u);
        } else if (level > 0u) {
            --level;
        } else {
            // the ray stays over the receiver's plane: what a pixel shows on or under it is not in the ray's way
            if (dot(n, receiver(int2(at), d) - p) <= 0.002 * z + 0.002) {
                last = lerp(begin, end, tb);
                a = b;
                continue;
            }
            float3 value;
            if (min(za, zb) <= d * 1.02 + gParams.trace.y && lit_hit(int2(at), dir, last, p, value, hit)) {
                outcome = 0;
                return value;
            }
            break;
        }
    }
    return world_ray(p, n, dir, last, outcome, hit);
}

// source: chuang2006, own, manual 15 "Reading a frame"
float lobe(float3 dir, float3 axis, float power) { return 0.5 * (power + 1.0) * pow(saturate(dot(dir, axis)), power); }
// source: own, manual 15 "Reading a frame"
float noise(uint2 id, uint2 offset) { return bindless_load(gParams.grid.z, int3((id + offset) & 63u, 0)).r; }
// source: frisch2025, own, manual 15 "Reading a frame"
float along(float start, uint k, uint step) { return frac(start + float((k * step) >> 8u) / 16777216.0); }

// a bright point the rays of a neighbouring group found in the last frame, w its share of the rays
// source: own, manual 15 "Reading a frame"
float4 point_guide(float3 p, float3 n, float2 jitter, out float power) {
    power = 1.0;
    if (gParams.guide.x == 0xffffffffu) return float4(n, 0);
    float4 clip = mul(gParams.previous, float4(p, 1));
    float2 uv = to_uv(clip);
    if (clip.w <= 0 || any(uv < 0) || any(uv >= 1)) return float4(n, 0);
    int2 tile = clamp(int2(floor(uv * float2(gParams.size.zw) / 8.0 + jitter)), int2(0), int2(gParams.guide.yz) - 1);
    float4 found = bindless_load(gParams.guide.x, int3(tile, 0));
    float3 to = found.xyz + gParams.shift.xyz - p;
    float far = length(to);
    if (found.w <= 0 || dot(to, n) <= 0.02 * far) return float4(n, 0);
    power = clamp(16.0 * far * far, 8.0, 512.0);
    return float4(to / far, 0.45);
}

// source: pharr2023, krivanek2005, bitterli2020, own, manual 15 "Reading a frame"
[shader("compute")]
[numthreads(8, 8, 1)]
void csGather(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex, uint3 group : SV_GroupID) {
    tLevels = gFrame.dims.z;
    gFound[lane] = 0;
    if (all(id.xy < gParams.size.zw)) {
        int2 px = source_pixel(int2(id.xy));
        float z = gDepth.Load(int3(px, 0));
        float4 result = float4(0, 0, 0, 4);
        if (z < gParams.eye.w * 0.9999 && z > 0) {
            float3 n = normalize(gNormals.Load(int3(px, 0)).xyz);
            float3 p = receiver(px, z);
            uint count = gParams.grid.x == 2u || (gParams.grid.w & 2u) != 0u ? 1u : 2u;
            float b0 = noise(id.xy, uint2(0)), b1 = noise(id.xy, uint2(37, 17)), b2 = noise(id.xy, uint2(11, 47)), b3 = noise(id.xy, uint2(29, 5));
            uint f = gParams.grid.y;
            float4 cells = light_guide(p, n, (float3(along(b2, f, 3518319155u), along(b3, f, 2882110345u), along(b0, f, 2360945575u)) - 0.5) * 2.0);
            float power;
            float4 spot = point_guide(p, n, float2(along(b1, f, 3242174889u), along(b3, f, 2447445414u)) - 0.5, power);
            cells.w *= 1.0 - spot.w;
            float3 sum = 0;
            float nearness = 0;
            for (uint r = 0u; r < count; ++r) {
                // one ray balanced over the cosine and the two guides: its mean stays the irradiance over pi
                uint k = f * count + r;
                float2 u = float2(along(b0, k, 3242174889u), along(b1, k, 2447445414u));
                float pick = along(b2, k, 2654435769u);
                float3 dir = pick < spot.w ? around(spot.xyz, power, u) : pick < spot.w + cells.w ? around(cells.xyz, kGuidePower, u) : around(n, 1.0, u);
                float cosine = dot(dir, n);
                float code = 4.0;
                if (cosine > 0.0) {
                    float mixed = cosine * (1.0 - spot.w - cells.w) + spot.w * lobe(dir, spot.xyz, power) + cells.w * lobe(dir, cells.xyz, kGuidePower);
                    float3 at;
                    float share = cosine / max(1e-6, mixed);
                    float3 light = trace_ray(p, n, dir, z, code, at) * share;
                    sum += light;
                    if (code < 1.5) nearness += share / max(0.05, length(at - p));
                    float bright = luminance_gi(light);
                    if (bright > gFound[lane].w) gFound[lane] = float4(at - gParams.eye.xyz, min(bright, 65504.0));
                }
                if (r == 0u) result.a = code;
            }
            result.rgb = clamp(sum / float(count), 0, 65504);
            result.a += pack_nearness(nearness / float(count));
        }
        gOut.Store(id.xy, result);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0u) return;
    // one point a group, picked by the light it brought; the kept one fades, so a light that went out is forgotten
    float4 keep = 0;
    if (gParams.guide.x != 0xffffffffu) {
        keep = bindless_load(gParams.guide.x, int3(group.xy, 0));
        keep.xyz += gParams.shift.xyz - gParams.eye.xyz;
        keep.w *= 0.85;
    }
    float pick = noise(group.xy, uint2(3, 41));
    for (uint i = 0u; i < 64u; ++i) {
        float4 found = gFound[i];
        if (found.w <= 0.0) continue;
        float total = keep.w + found.w;
        if (along(pick, gParams.grid.y * 64u + i, 2654435769u) * total < found.w) keep.xyz = found.xyz;
        keep.w = total;
    }
    gGuide.Store(group.xy, float4(keep.xyz, min(keep.w, 65504.0)));
}
