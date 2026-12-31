import octahedral;
import depth_pyramid;

struct JageParams {
    uint4 size, grid, lit, guide;
    float4 eye, anchor, projection, trace, exposure, shift;
    float4x4 world, view_projection, previous;
    float4 events[4], rotations[16];
    DepthPyramidInfo pyramid;
};
ConstantBuffer<JageParams> gParams;

// source: cigolle2014, own, manual 15 "Reading a frame"
float3 unpack_normal(float word) {
    return octahedral_decode(float2(float(uint(word) & 31u), float(uint(word) >> 5u)) / 31.0);
}

// source: own, manual 15 "Reading a frame"
float3 receiver(int2 pixel, float z) {
    float2 ndc = (float2(pixel) + 0.5) / float2(gParams.size.xy) * float2(2, -2) + float2(-1, 1);
    float2 xy = gParams.trace.z > 0.5 ? (ndc - gParams.projection.zw) : (ndc + gParams.projection.zw) * z;
    return mul(gParams.world, float4(xy / gParams.projection.xy, -z, 1)).xyz;
}

// Perspective divide and viewport scale. source: own, manual 07 "Shader arithmetic"
float2 to_uv(float4 clip) {
    return clip.xy / max(clip.w, 1e-6) * float2(0.5, -0.5) + 0.5;
}
// how fast light changes over a surface: the mean inverse distance of what its rays hit (1/m, 0 under a bare sky). Light is averaged over at
// most kReach of that distance (Ward's irradiance gradient), so a wall's bounce stays beside the wall
static const float kReach = 0.15;
static const float kFloor = 0.05;  // and at least this part of the picture's height, since beside a corner that distance goes to 0

// in the fraction beside a ray's outcome
// source: own, manual 15 "Reading a frame"
float pack_nearness(float v) { return min(v / (1.0 + v), 0.98); }
// source: own, manual 15 "Reading a frame"
float unpack_nearness(float word) { float f = frac(word); return f / (1.0 - f); }
// source: khronos-data-format
float luminance_gi(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
// Clamped grid index. source: own, manual 07 "Shader arithmetic"
int2 source_pixel(int2 p) { return clamp(p * int(gParams.grid.x), int2(0), int2(gParams.size.xy) - 1); }
// Clamp to the trace extent. source: own, manual 07 "Shader arithmetic"
int2 trace_pixel(int2 p) { return clamp(p, int2(0), int2(gParams.size.zw) - 1); }
// kFloor in metres at a receiver, on a surface facing the camera
// source: own, manual 15 "Reading a frame"
float floor_reach(int2 pixel, float z, float3 p) { return kFloor * float(gParams.size.y) * length(receiver(pixel + int2(1, 0), z) - p); }
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_RGBA [format("rgba16f")]
#else
#define JAGE_RGBA
#endif
