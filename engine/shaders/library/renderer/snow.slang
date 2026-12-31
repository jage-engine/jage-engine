// source: own, manual 38 "The law of the lying snow"
// Lying snow (manual 38, "Lying snow"): the one law every opaque surface's JAGE_SNOW form asks what lies on it.
module snow;
import common;
import overhead;
import relief;
__exported import snow_law;

// what lies on a point: its share, the surface's normal under and in the snow and how far it turned, the snow's own occlusion
public struct SnowCover { public float cover; public float3 normal; public float3 turn; public float occlusion; };
public static const float kSnowSmoothness = 0.3;
public static const float3 kSnowF0 = float3(0.04, 0.04, 0.04);
static const float kSnowRim = 0.12;       // metres a closed patch stands over the ground beside it, at its edge
static const float kSnowTile = 4096.0;    // metres after which the relief repeats along each of the wind's axes

// each wave along the wind and across it in metres, its part of the relief that decides the cover (their sum has the deviation 1), its depth in metres
static const int kSnowWaves = 5;
static const float4 kSnowWave[5] = {float4(16.0, 8.0, 4.747, 0.35), float4(4.0, 2.0, 2.658, 0.12), float4(1.0, 0.5, 1.424, 0.03), float4(0.25, 0.25, 0.665, 0.012), float4(0.03125, 0.03125, 0.0, 0.003)};

// `vertex_normal` and `normal` on the lit side, `occlusion` the material's own: its cracks fill first. Whatever keeps the snow off a point is a
// factor of `takes`; a surface a vertex stage moves is not `still`: it takes the mean, for the relief stands in the world
public SnowCover snow_on(float3 position, float3 vertex_normal, float3 normal, float occlusion, float takes = 1.0, bool still = true) {
    SnowCover o;
    o.cover = 0.0;
    o.normal = normal;
    o.turn = float3(0.0, 0.0, 0.0);
    o.occlusion = 1.0;
    float2 along = gCamera.snow_wind.xy, across = float2(-along.y, along.x);
    float share = takes * snow_share(gCamera.snow, gCamera.snow_wind, position.y, snow_up(vertex_normal, normal, along)) * (1.24 - 0.24 * occlusion);
    if (share > 0.0) share *= overhead_open(position, vertex_normal);
    if (share <= 0.0) return o;
    float relief = 0.0, resolved = 0.0;
    float2 rise = float2(0.0, 0.0), tilt = float2(0.0, 0.0);
    if (still) {
        // metres a pixel spans on the surface, the mean of both ways
        float3 eye = gCamera.position.xyz - position;
        bool flat_view = gCamera.projection[3][3] != 0.0;
        float depth = flat_view ? 1.0 : -mul(gCamera.view, float4(position, 1.0)).z;
        float facing = abs(dot(vertex_normal, flat_view ? gCamera.view[2].xyz : eye / max(length(eye), 1e-4)));
        float footprint = depth * 2.0 / (abs(gCamera.projection[1][1]) * gCamera.viewport.y) / sqrt(max(facing, 0.05));
        float2 at = float2(dot(position.xz, along), dot(position.xz, across));
        [unroll] for (int k = 0; k < kSnowWaves; ++k) {
            float4 w = kSnowWave[k];
            float shown = saturate(2.0 - 4.0 * footprint / w.y);
            if (shown > 0.0) {
                float2 cells = 1.0 / w.xy;
                float3 n = relief_wave(at * cells + gCamera.snow_place.xy * cells, uint2(kSnowTile * cells) - 1u, uint(k)) * shown;
                float2 slope = n.yz * cells;
                relief += w.z * n.x;
                rise += w.z * slope;
                tilt += w.w * slope;
                resolved += w.z * w.z * kReliefNoise * kReliefNoise * shown * shown;
            }
        }
    }
    float2 cover = relief_cover(share, relief, resolved);
    tilt = cover.x * tilt + cover.y * kSnowRim * rise;
    float3 lean = float3(along.x * tilt.x + across.x * tilt.y, 0.0, along.y * tilt.x + across.y * tilt.y);
    float3 body = normalize(lerp(normal, vertex_normal, 0.75 * cover.x));
    o.cover = cover.x;
    o.normal = normalize(body - (lean - body * dot(lean, body)));
    o.turn = o.normal - normal;
    o.occlusion = lerp(0.75, 1.0, saturate(0.5 + 0.18 * relief));
    return o;
}

// whether an instance and its material take the snow at all: snow_on's `takes`
public float snow_takes(uint instance_flags, uint features) { return (instance_flags & kInstanceNoSnow) != 0u || (features & kFeatureNoSnow) != 0u ? 0.0 : 1.0; }

public float3 snow_over(float3 surface, float3 snow, float cover) { return lerp(surface, snow, cover); }
public float snow_over(float surface, float snow, float cover) { return lerp(surface, snow, cover); }
