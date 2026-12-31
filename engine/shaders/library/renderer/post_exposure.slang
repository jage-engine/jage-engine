// source: own, manual 15 "Debug view"
// The exposure debug view (manual 15): the exposed frame in false colour by stops from middle grey.
import bindless;
import post_common;

struct ExposureDebugPush { uint source; uint sampler; uint pad0; uint pad1; };
ConstantBuffer<ExposureDebugPush> gPush;

[shader("fragment")]
float4 fsDebug(FullscreenOut i) : SV_Target0 {
    float3 c = sample_level(gPush.source, gPush.sampler, i.uv, 0.0).rgb;
    float stops = log2(max(luminance(max(c, 0.0)), 1e-8) / 0.18);
    if (stops >= 2.47) return float4(1.0, 0.0, 0.0, 1.0);
    if (stops >= 1.5) return float4(1.0, 0.85, 0.0, 1.0);
    if (stops < -6.5) return float4(0.0, 0.0, 0.35, 1.0);
    if (stops < -4.0) return float4(0.0, 0.25, 1.0, 1.0);
    if (abs(stops) < 0.25) return float4(0.0, 0.8, 0.2, 1.0);
    float g = saturate((stops + 4.0) / 5.5);
    return float4(g, g, g, 1.0);
}
