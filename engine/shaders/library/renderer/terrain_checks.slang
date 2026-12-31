// source: own, manual 42 "The checks"
// The terrain checks' fullscreen stage (manual 42): where the depth-normals prepass saw nothing nearer than `far`.
import bindless;
import post_common;

struct PrepassPush { uint source; uint sampler; float far; float pad0; float pad1; float pad2; float pad3; float pad4; };
ConstantBuffer<PrepassPush> gPush;

[shader("fragment")]
float4 fsTerrainPrepassBeyond(FullscreenOut i) : SV_Target0 {
    float depth = sample_level(gPush.source, gPush.sampler, i.uv, 0.0).r;
    return float4(depth > gPush.far ? 1.0 : 0.0, 0.0, 0.0, 1.0);
}
