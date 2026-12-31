// The default 13 2D units beside the camera's pass textures: over WebGPU's 16 sampled textures a stage on WGSL (test_gles.cpp).
import bindless;
import common;
import lighting;

[shader("fragment")]
float4 fsOver(float4 position : SV_Position) : SV_Target0 {
    float2 uv = position.xy / 64.0;
    return sample_bindless(1u, 0u, uv) + float4(environment_reflection(float3(0.0, 1.0, 0.0), 0.5), shadow_load(gCamera.shadow_atlas, 0u, uv));
}
