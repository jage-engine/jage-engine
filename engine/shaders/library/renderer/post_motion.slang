// Motion blur: the mean of the picture along each pixel's own velocity (Rosado 2007, GPU Gems 3, chapter 27), clamped to a maximum length.
// source: rosado2007, own, manual 15 "Post-processing volume stack"
import bindless;
import post_common;

// params: intensity, clamp (uv), 1/w, far plane; projection: P00, P11 and the third column's x, y (orthographic: the translation)
struct MotionPush { uint source; uint velocity; uint sampler; uint taps; float4 params; uint depth; uint camera_only; uint ortho; uint pad; float4 projection; float4x4 reproject; };
ConstantBuffer<MotionPush> gPush;

[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

// the camera's own motion (Rosado 2007, 27.2): the pixel's view position from its linear depth, projected by the last frame's view projection
float2 camera_velocity(float2 uv) {
    float d = sample_level(gPush.depth, gPush.sampler, uv, 0.0).r;
    if (d <= 0.0) d = gPush.params.w;
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 p = gPush.projection;
    float2 xy = gPush.ortho != 0u ? (ndc - p.zw) / p.xy : (ndc + p.zw) * d / p.xy;
    float4 prev = mul(gPush.reproject, float4(xy, -d, 1.0));
    return (ndc - prev.xy / max(prev.w, 1e-5)) * float2(0.5, -0.5);
}

[shader("fragment")]
float4 fsMain(FullscreenOut i) : SV_Target0 {
    float2 v = (gPush.camera_only != 0u ? camera_velocity(i.uv) : sample_level(gPush.velocity, gPush.sampler, i.uv, 0.0).rg) * gPush.params.x;
    float len = length(v);
    if (len > gPush.params.y) v *= gPush.params.y / len;
    float3 sum = 0;
    int taps = (int)gPush.taps;
    for (int k = 0; k < taps; ++k) {
        float t = ((float)k + 0.5) / (float)taps - 0.5;
        sum += sample_level(gPush.source, gPush.sampler, i.uv + v * t, 0.0).rgb;
    }
    return float4(sum / (float)taps, 1.0);
}
