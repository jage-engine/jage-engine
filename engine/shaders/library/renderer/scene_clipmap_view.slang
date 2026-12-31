// source: own, manual 15 "Scene clipmap"
// Debug view 17 (manual 15): the radiance a ray reads that arrives at each surface against its normal, over the lit frame.
import bindless;
import bindless_volume;
import post_common;
#include "bindless_ops.slang"
#include "scene_clipmap_common.slang"
#define JAGE_CLIPMAP_HIT 1
#define JAGE_CLIPMAP_BOXES 1
#include "scene_clipmap_march.slang"

struct ClipmapView {
    float4 top_left, x_extent, y_extent, z_extent;  // the camera's near-plane frame in world orientation
    float4 proj;                                    // 1 / near, 1 / far, orthographic, far
    float4 eye;                                     // the camera from the frame anchor in metres, w the pre-exposure
};
ConstantBuffer<ClipmapView> gView;

// gPush: level the prepass depth, ox the prepass normals, sx and sy the frame's size

[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

[shader("fragment")]
float4 fsClipmapView(FullscreenOut input) : SV_Target {
    const int2 size = int2(int(gPush.sx), int(gPush.sy));
    const int2 pixel = clamp(int2(input.position.xy), int2(0, 0), size - 1);
    const float depth = bindless_load(gPush.level, int3(pixel, 0)).r;
    if (depth >= gView.proj.w * 0.9999) discard;
    const float2 uv = (float2(pixel) + 0.5) / float2(size);
    const float3 on_plane = gView.top_left.xyz + uv.x * gView.x_extent.xyz + uv.y * gView.y_extent.xyz;
    const float3 p = gView.eye.xyz + (gView.proj.z > 0.5 ? on_plane + gView.z_extent.xyz * (depth * gView.proj.y) : on_plane * (depth * gView.proj.x));
    const float3 n = normalize(bindless_load(gPush.ox, int3(pixel, 0)).xyz);
    uint nearest;
    float3 face;
    const float lift = gFrame.level[0].place.w * 0.125;
    const float t = box_before(p + n * lift, -n, 2.0 * lift, 0.0, nearest, face);
    if (t >= 0.0) return float4(box_radiance(nearest, p + n * (lift - t), face) * gView.eye.w, 1.0);
    const uint levels = gFrame.dims.z;
    for (uint level = 0u; level < levels; ++level) {
        const ClipmapLevelGpu l = gFrame.level[level];
        const float3 v = (p - l.place.xyz) / l.place.w;
        // the first free voxel along the normal, half a voxel or one and a half over the point, and the voxel a step under it
        ClipmapHit h;
        h.metres = 0.0;
        h.level = level;
        h.free = int3(floor(v + n * 0.5));
        h.solid = int3(floor(v - n * 0.5));
        const int3 lo = gFrame.valid_lo[level].xyz * 2, hi = gFrame.valid_hi[level].xyz * 2;
        if (any(h.solid < lo) || any(h.solid >= hi) || any(h.free < lo) || any(h.free >= hi)) continue;
        if (sdf_at(level, h.free) == 0u) {
            h.solid = h.free;
            h.free = int3(floor(v + n * 1.5));
            if (any(h.free < lo) || any(h.free >= hi)) continue;
        }
        h.has_free = sdf_at(level, h.free) != 0u;
        return float4(clipmap_hit_radiance(h, -n) * gView.eye.w, 1.0);
    }
    return float4(0.15, 0.15, 0.15, 1.0);
}
