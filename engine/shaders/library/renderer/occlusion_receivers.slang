// source: own, manual 15 "Shadow views"
// The receivers' atlas of the shadow views' occlusion test (manual 15): per tested view and reached froxel its light-space rectangle at its farthest depth.
#define JAGE_PRECISE_FLOAT 1
#include "instance_id.slang"

#include "camera_depth.slang"
ByteAddressBuffer gOccFroxels;
ByteAddressBuffer gOccReceivers;

// receiver words (occlusion.cpp ReceiverWord): the camera's view-space solve, the slice distances, a pixel, the slices' raster depths, then per view its block
static const uint kRSolve = 0u, kRSlices = 10u, kRPixel = 37u, kRSliceZ = 41u, kRViews = 72u, kRViewWords = 32u;
static const uint kVMatrix = 0u, kVForward = 16u, kVTileX = 20u, kVTileY = 21u, kVPad = 22u, kVDepthPad = 23u, kVTile = 24u, kVAtlas = 25u;
static const uint kFroxelsX = 32u, kFroxelsY = 18u, kFroxelsZ = 24u, kChunkSlices = 8u;

float R(uint i) { return asfloat(gOccReceivers.Load(i * 4u)); }

struct VSOut {
    float4 position : SV_Position;
};

// A froxel corner in the camera's view space from its window corner and its distance along the view.
float3 view_corner(float2 ndc, float d) {
    float w = R(kRSolve + 5u) - R(kRSolve + 4u) * d;
    float rx = ndc.x * w + R(kRSolve + 0u) * d - R(kRSolve + 1u);
    float ry = ndc.y * w + R(kRSolve + 2u) * d - R(kRSolve + 3u);
    return float3(R(kRSolve + 6u) * rx + R(kRSolve + 7u) * ry, R(kRSolve + 8u) * rx + R(kRSolve + 9u) * ry, -d);
}

float4 light_clip(uint at, float3 v) {
    return float4(((R(at + 0u) * v.x + R(at + 4u) * v.y) + R(at + 8u) * v.z) + R(at + 12u), ((R(at + 1u) * v.x + R(at + 5u) * v.y) + R(at + 9u) * v.z) + R(at + 13u),
                  ((R(at + 2u) * v.x + R(at + 6u) * v.y) + R(at + 10u) * v.z) + R(at + 14u), ((R(at + 3u) * v.x + R(at + 7u) * v.y) + R(at + 11u) * v.z) + R(at + 15u));
}

// One quad per tested view and chunk of a froxel column's slices: off the target where the camera does not reach it or it misses the tile.
[shader("vertex")]
VSOut vsReceivers(uint vid : SV_VertexID, uint iid : SV_JageInstance) {
    VSOut o;
    o.position = float4(2.0, 2.0, 0.5, 1.0);
    uint columns = kFroxelsX * kFroxelsY, chunks = columns * (kFroxelsZ / kChunkSlices);
    uint view = iid / chunks, column = iid % columns, k = ((iid % chunks) / columns) * kChunkSlices;
    // a column's reached slices run from the first up to its farthest occluder depth, the same over the column
    uint reach = gOccFroxels.Load((column + k * columns) * 4u);
    if (reach == 0u) return o;
    uint i = column % kFroxelsX, j = column / kFroxelsX;
    // nothing the camera sees lies past the farthest occluder depth over the column's rectangle: its far side stops there
    float z = asfloat(reach);
    float d_near = R(kRSlices + k), d_far = R(kRSlices + k + kChunkSlices);
    for (uint s = k; s < k + kChunkSlices; ++s) {
        float z0 = R(kRSliceZ + s), z1 = R(kRSliceZ + s + 1u);
        if (!camera_slice_ends_past(z0, z1, z)) continue;
        // the distance is convex in the raster depth, so the slice's chord bounds it from above without an inversion near depth 1
        float t = saturate((z - z0) / (z1 - z0));
        float d0 = R(kRSlices + s), d1 = R(kRSlices + s + 1u);
        d_far = min(d1, (d0 + t * (d1 - d0)) * 1.001 + 0.001);
        break;
    }
    uint at = kRViews + view * kRViewWords;
    float tile = R(at + kVTile), pad = R(at + kVPad), depth_pad = R(at + kVDepthPad);
    float4 forward = float4(R(at + kVForward), R(at + kVForward + 1u), R(at + kVForward + 2u), R(at + kVForward + 3u));
    float2 pixel = float2(R(kRPixel), R(kRPixel + 1u));
    float2 x = float2(float(i) / float(kFroxelsX), float(i + 1u) / float(kFroxelsX)) * 2.0 - 1.0 + float2(-pixel.x, pixel.x);
    float2 y = 1.0 - float2(float(j + 1u) / float(kFroxelsY), float(j) / float(kFroxelsY)) * 2.0 + float2(-pixel.y, pixel.y);
    float4 clips[8];
    for (uint c = 0u; c < 8u; ++c) clips[c] = light_clip(at + kVMatrix, view_corner(float2((c & 1u) != 0u ? x.y : x.x, (c & 2u) != 0u ? y.y : y.x), (c & 4u) != 0u ? d_far : d_near));
    float2 lo = float2(3.0e38, 3.0e38), hi = float2(-3.0e38, -3.0e38);
    float far_depth = -3.0e38;
    bool whole = false, any = false;
    // the chunk's part before the view's near plane: its corners there and its edges' crossings of the plane (no receiver behind it reads the view)
    for (uint n = 0u; n < 20u; ++n) {
        float4 clip;
        if (n < 8u) {
            clip = clips[n];
            if (!(clip.z >= 0.0)) continue;
        } else {
            uint e = n - 8u, axis = e / 4u, bit = 1u << axis;
            uint c0 = axis == 0u ? (e & 3u) << 1u : axis == 1u ? (e & 1u) | ((e & 2u) << 1u) : (e & 3u);
            float4 p0 = clips[c0], p1 = clips[c0 | bit];
            if ((p0.z >= 0.0) == (p1.z >= 0.0)) continue;
            clip = lerp(p0, p1, p0.z / (p0.z - p1.z));
            clip.z = max(clip.z, 0.0);
        }
        any = true;
        if (!(clip.w > 1.0e-6)) { whole = true; continue; }
        float2 ndc = clip.xy / clip.w;
        float2 t = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * tile;
        lo = min(lo, t);
        hi = max(hi, t);
        // the point moved away from the light by the reach of a receiver's plane across the filter
        float4 pushed = clip + forward * (depth_pad * (forward.w > 0.5 ? clip.w : 1.0));
        far_depth = max(far_depth, pushed.z / max(pushed.w, 1.0e-6));
    }
    if (!any) return o;
    float2 a = float2(0.0, 0.0), b = float2(tile, tile);
    float depth = 1.0;
    if (!whole) {
        a = clamp(floor(lo) - pad, 0.0, tile);
        b = clamp(floor(hi) + 1.0 + pad, 0.0, tile);
        depth = clamp(far_depth, 0.0, 1.0);
        if (!(b.x > a.x) || !(b.y > a.y)) return o;
    }
    uint corner = vid % 6u;
    float2 q = float2(corner == 1u || corner == 3u || corner == 4u ? b.x : a.x, corner >= 2u && corner != 3u ? b.y : a.y);
    float2 atlas_at = (float2(R(at + kVTileX), R(at + kVTileY)) + q) / R(at + kVAtlas);
    o.position = float4(atlas_at.x * 2.0 - 1.0, 1.0 - atlas_at.y * 2.0, depth, 1.0);
    return o;
}

[shader("fragment")]
float4 fsReceivers(VSOut i) : SV_Target0 {
    return float4(i.position.z, 0.0, 0.0, 0.0);
}
