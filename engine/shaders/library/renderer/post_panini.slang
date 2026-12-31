// Panini projection: params xy view extents, z distance, w crop scale.
import bindless;
import post_common;

struct PaniniPush { uint source; uint sampler; uint pad0; uint pad1; float4 params; };
ConstantBuffer<PaniniPush> gPush;

// Full-screen vertex. source: own, manual 07 "Shader arithmetic"
[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

// Sharpless, Postle and German (2010): Panini coordinates back to the perspective plane.
// source: sharpless2010
float2 panini_generic(float2 view_pos, float d) {
    float x = view_pos.x;
    float eye = 1.0 + d;
    float h = x * x + eye * eye;
    float shear = x * d;
    float root = sqrt(h - shear * shear);
    float cyl = (eye * root - shear * x) / h + d;
    return view_pos * (cyl / eye) / (cyl - d);
}

// source: own, manual 15 "Post-processing volume stack"
[shader("fragment")]
float4 fsMain(FullscreenOut i) : SV_Target0 {
    float2 extents = gPush.params.xy;
    float2 view_pos = (2.0 * i.uv - 1.0) * extents * gPush.params.w;
    float2 projected = panini_generic(view_pos, gPush.params.z);
    float2 uv = 0.5 * (projected / extents) + 0.5;
    return float4(sample_level(gPush.source, gPush.sampler, uv, 0.0).rgb, 1.0);
}
