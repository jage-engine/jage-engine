// The scene clipmap's direct light per cell (manual 15, "Scene clipmap"): the sun and local lights visible from each cell.
#define JAGE_CLIPMAP_BOXES 1
#include "scene_clipmap_common.slang"
#include "scene_clipmap_march.slang"

Texture3D<float4> gReach;
StructuredBuffer<uint> gLightBricks;  // per brick: level, then its first cell (window-relative)
StructuredBuffer<float4> gLights;     // per light: position (frame anchor metres) and range, colour, a spot's axis and outer cosine, its inner cosine
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_IMAGE_FORMAT(f) [format(f)]
#else
#define JAGE_IMAGE_FORMAT(f)
#endif
JAGE_IMAGE_FORMAT("rgba16f") WTexture3D<float4> gDirectOut;

groupshared float4 gsLight[16];  // per lane the irradiance it found, a the sun's lane open: one writer a word
groupshared float4 gsToward[16];

// the windowed inverse square and the spot cone of common.slang's punctual_attenuation
// source: lagarde2014, own, manual 15 "Scene clipmap"
float light_falloff(uint i, float3 l, float d2) {
    const float range = gLights[i * 4u].w;
    const float q = d2 / max(range * range, 1e-6);
    const float window = saturate(1.0 - q * q);
    float falloff = window * window / max(d2, 6.103515625e-5);
    const float4 axis = gLights[i * 4u + 2u];
    if (axis.w > -1.5) {
        const float cone = saturate((dot(-l, axis.xyz) - axis.w) / max(gLights[i * 4u + 3u].x - axis.w, 1e-4));
        falloff *= cone * cone;
    }
    return falloff;
}

// source: own, manual 15 "Scene clipmap"
void sample_wall(uint i, uint level, int3 o, float3 to, float dist, inout float3 toward, inout float falloff) {
    // At clearance two the far face of a free cell can touch a solid on each axis.
    const int3 back = 1 - 2 * (o & 1);
    const int3 across = o + 2 * back;
    const int3 lo = gFrame.derived_lo[level].xyz, hi = gFrame.derived_hi[level].xyz;
    const float3 side = float3(
        across.x >= lo.x && across.x < hi.x && sdf_at(level, int3(across.x, o.y, o.z)) == 0u ? float(back.x) : 0.0,
        across.y >= lo.y && across.y < hi.y && sdf_at(level, int3(o.x, across.y, o.z)) == 0u ? float(back.y) : 0.0,
        across.z >= lo.z && across.z < hi.z && sdf_at(level, int3(o.x, o.y, across.z)) == 0u ? float(back.z) : 0.0);
    const float count = dot(side, side);
    if (count == 0.0) return;
    const float v = gFrame.level[level].place.w;
    const float gap = -dot(to, side) / count;
    // Limit the wall distance in world space even where the grid grows coarse.
    const float span = min(v, 2.0 * gFrame.level[0].place.w);
    const float separation = 1.5 * v + gap;
    if (separation >= 3.0 * span) return;
    // Near grazing incidence sample the part of the face nearest the lamp.
    const float3 centre = to - 0.5 * v * float3(back);
    const float3 tangent = centre * (1.0 - abs(side));
    const float3 inset = clamp(tangent, -v, v) * (1.0 - smoothstep(0.0, v, gap));
    const float3 delta = centre - inset - v * side / count;
    const float weight = (1.0 - smoothstep(2.0 * v, 3.0 * v, dist))
                       * (1.0 - smoothstep(2.0 * span, 3.0 * span, separation));
    const float r2 = dot(delta, delta);
    const float3 dir = delta * rsqrt(max(r2, 1e-8));
    const float wall = light_falloff(i, dir, max(r2, 0.75 * v * v));
    const float3 flux = lerp(toward * falloff, dir * wall, weight);
    falloff = length(flux);
    toward = flux / max(falloff, 1e-8);
}

// whether a dynamic box near the cell stands in the way within `limit` metres (negative: no limit), as the trace tests them
// source: own, manual 15 "Scene clipmap"
bool boxed(float3 from, float3 dir, float limit, float voxel) {
    for (uint b = 0u; b < shadow_boxes(); ++b) {
        const float4 cr = gBoxes[b * kBoxStride];
        if (length(cr.xyz - from) >= cr.w * 3.0 + voxel * 2.0) continue;
        const float t = box_entry(from, dir, b);
        if (t >= 0.0 && (limit < 0.0 || t < limit)) return true;
    }
    return false;
}
// source: cigolle2014, own, manual 15 "Scene clipmap"
uint octahedral5(float3 v) {
    const float l = abs(v.x) + abs(v.y) + abs(v.z);
    if (l <= 0.0) return 0u;
    float2 e = v.xy / l;
    if (v.z < 0.0) e = (1.0 - abs(e.yx)) * select(e.xy >= 0.0, float2(1.0, 1.0), float2(-1.0, -1.0));
    const uint2 q = uint2(round(saturate(e * 0.5 + 0.5) * 31.0));
    return q.x | (q.y << 5u);
}

// One group a cell: lane 0 marches towards the sun, lane k the k-th light of the list that reaches the cell; lane 0 sums in lane order.
// source: w3c2018, own, manual 15 "Scene clipmap"
[shader("compute")]
[numthreads(16, 1, 1)]
void csDirect(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint brick = group.x / uint(kCellsPerBrick);
    if (brick >= gPush.count) return;
    const uint level = gLightBricks[brick * 4u] & 255u;
    const int3 cell = int3(int(gLightBricks[brick * 4u + 1u]), int(gLightBricks[brick * 4u + 2u]), int(gLightBricks[brick * 4u + 3u])) + int3(int(group.x % uint(kCellsPerBrick)), int(group.y), int(group.z));
    const ClipmapLevelGpu l = gFrame.level[level];
    const int3 texel = march_cell_texel(level, cell);
    const uint4 rb = unpack_bytes(gReach.Load(int4(texel, 0)));
    const uint reach = rb.x | (rb.y << 8u) | (rb.z << 16u) | (rb.w << 24u);
    const int3 o = origin_voxel(cell, int((reach >> 26u) & 7u));
    const uint clearance = sdf_at(level, o);
    // a cell works with a valid reach, an origin and a surface within four voxels of it
    if ((reach & (1u << 29u)) != 0u || (reach & (1u << 31u)) == 0u || clearance > 4u) {
        if (lane == 0u) gDirectOut.Store(uint3(texel), float4(0.0, 0.0, 0.0, 0.0));
        return;
    }
    const float3 from = l.place.xyz + (float3(o) + 0.5) * l.place.w;
    float4 mine = float4(0.0, 0.0, 0.0, 0.0);
    float3 toward = float3(0.0, 0.0, 0.0);
    if (lane == 0u) {
        if (gFrame.misc.y != 0u && march(level, o, gFrame.sun.xyz, -1.0).metres < 0.0 && !boxed(from, normalize(float3(gFrame.sun.xyz)), -1.0, l.place.w)) mine.a = 1.0;
    } else if (lane <= gFrame.light.y) {
        int pick = -1;
        uint found = 0u;
        for (uint i = 0u; i < gFrame.light.x && pick < 0; ++i) {
            const float4 pr = gLights[i * 4u];
            if (length(pr.xyz - from) >= pr.w) continue;
            ++found;
            if (found == lane) pick = int(i);
        }
        if (pick >= 0) {
            const float3 to = gLights[uint(pick) * 4u].xyz - from;
            const float d2 = dot(to, to);
            const float major = max(abs(to.x), max(abs(to.y), abs(to.z)));
            const float dist = sqrt(d2);
            bool visible = true;
            if (major > 0.0) {
                const int3 d = int3(round(to / major * 1024.0));
                toward = to / dist;
                visible = march(level, o, d, dist).metres < 0.0 && !boxed(from, toward, dist, l.place.w);
            }
            if (visible) {
                float falloff = major > 0.0 ? light_falloff(uint(pick), toward, d2) : 0.0;
                if (clearance == 2u && dist < 3.0 * l.place.w && gLights[uint(pick) * 4u + 2u].w <= -1.5)
                    sample_wall(uint(pick), level, o, to, dist, toward, falloff);
                mine.rgb = gLights[uint(pick) * 4u + 1u].rgb * falloff;
            } else {
                toward = float3(0.0, 0.0, 0.0);
            }
        }
    }
    gsLight[lane] = mine;
    gsToward[lane] = float4(toward, 0.0);
    GroupMemoryBarrierWithGroupSync();
    if (lane != 0u) return;
    float3 sum = float3(0.0, 0.0, 0.0), mean = float3(0.0, 0.0, 0.0);
    for (uint k = 1u; k < 16u; ++k) {
        sum += gsLight[k].rgb;
        mean += gsToward[k].xyz * dot(gsLight[k].rgb, float3(0.2126, 0.7152, 0.0722));
    }
    const uint code = (gsLight[0].a > 0.5 ? 1u : 0u) | (octahedral5(mean) << 1u);
    gDirectOut.Store(uint3(texel), float4(sum, float(code)));
}
