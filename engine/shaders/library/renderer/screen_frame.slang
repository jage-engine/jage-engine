// A camera's frame for passes that work on the prepass and the last frame's lit colour (manual 15, "Traced reflections"); included after common and depth_pyramid.
struct ScreenFrame {
    uint4 size;                // the frame's width and height, the pass's width and height
    uint4 grid;                // source pixels a texel, the frames since the last cut, the blue noise's bindless index, flags (kScreen*)
    uint4 lit;                 // the lit history's mips, bindless
    uint4 lit_shape;           // source pixels a texel of its mip 0, its mips, the width and height of the frame it holds
    float4 eye;                // the camera relative to the render origin, w the far plane
    float4 forward;            // its view direction, w the near plane
    float4 projection;         // the raster projection's scales and centre offsets
    float4 anchor;             // from the render origin to the scene clipmap's anchor, w this frame's pre-exposure
    float4 previous_eye;       // the last frame's camera relative to this render origin, w its far plane
    float4 previous_forward;   // w its pre-exposure
    float4 previous_projection;
    float4x4 world;
    float4x4 view_projection;
    float4x4 previous;         // the last raster view-projection on positions relative to this render origin
    float4x4 previous_world;
    DepthPyramidInfo pyramid;
};
ConstantBuffer<ScreenFrame> gScreen;
static const uint kScreenHistory = 1u, kScreenLit = 2u, kScreenOrthographic = 4u;
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_RGBA16F [format("rgba16f")]
#define JAGE_RG16F [format("rg16f")]
#else
#define JAGE_RGBA16F
#define JAGE_RG16F
#endif

// source: own, manual 15 "Traced reflections"
bool screen_ortho() { return (gScreen.grid.w & kScreenOrthographic) != 0u; }
// source: own, manual 15 "Traced reflections"
bool screen_sky(float z) { return z <= 0.0 || z >= gScreen.eye.w * 0.9999; }
// Camera projection and view direction (source: own, manual 15 "Camera math")
float3 screen_point_of(float2 pixel, float z, float4 projection, float4x4 world) {
    float2 ndc = pixel / float2(gScreen.size.xy) * float2(2.0, -2.0) + float2(-1.0, 1.0);
    float2 xy = screen_ortho() ? ndc - projection.zw : (ndc + projection.zw) * z;
    return mul(world, float4(xy / projection.xy, -z, 1.0)).xyz;
}
// the surface under a pixel's centre at eye depth z, relative to the render origin
// Camera projection and view direction (source: own, manual 15 "Camera math")
float3 screen_point(int2 pixel, float z) { return screen_point_of(float2(pixel) + 0.5, z, gScreen.projection, gScreen.world); }
// Camera projection and view direction (source: own, manual 15 "Camera math")
float3 previous_point(float2 uv, float z) { return screen_point_of(uv * float2(gScreen.size.xy), z, gScreen.previous_projection, gScreen.previous_world); }
// Camera projection and view direction (source: own, manual 15 "Camera math")
float3 screen_view(float3 p) { return screen_ortho() ? -gScreen.forward.xyz : normalize(gScreen.eye.xyz - p); }
// Perspective divide and viewport scale (source: own, manual 15 "Camera math")
float2 clip_uv(float4 clip) { return clip.xy / max(clip.w, 1e-6) * float2(0.5, -0.5) + 0.5; }
// Projection on the view axis (source: own, manual 15 "Camera math")
float previous_depth(float3 p) { return dot(p - gScreen.previous_eye.xyz, gScreen.previous_forward.xyz); }
// Clamped pixel coordinates (source: own, manual 15 "Traced reflections")
int2 source_pixel(int2 texel) { return clamp(texel * int(gScreen.grid.x), int2(0, 0), int2(gScreen.size.xy) - 1); }
// Clamped pixel coordinates (source: own, manual 15 "Traced reflections")
int2 pass_texel(int2 texel) { return clamp(texel, int2(0, 0), int2(gScreen.size.zw) - 1); }
// source: w3c2018
float screen_luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
