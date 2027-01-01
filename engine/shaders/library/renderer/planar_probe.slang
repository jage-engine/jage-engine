// A planar probe's picture into the probe atlas (manual 15, "Planar reflection probes").
import bindless;
import light_limit;
#include "bindless_ops.slang"

struct PlanarPush {
    uint source, sampler;
    float2 texel;   // one texel of the source in uv
    float2 origin;  // the written square's corner in the target
    float side, gain;
};
ConstantBuffer<PlanarPush> gPush;

struct FullOut { float4 position : SV_Position; };
// Screen triangle from vertex index. source: own, manual 07 "Shader arithmetic"
[shader("vertex")]
FullOut vsMain(uint id : SV_VertexID) {
    FullOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
    return o;
}

// one level into its square, the border texel outside the picture
// source: own, manual 15 "Planar reflection probes"
[shader("fragment")]
float4 fsPlanarCopy(FullOut i) : SV_Target0 {
    float2 uv = (i.position.xy - gPush.origin - 1.0) / (gPush.side - 2.0);
    return float4(min(light_within(sample_bindless_level(gPush.source, gPush.sampler, uv, 0.0).rgb * gPush.gain, 65000.0), 65000.0), 1.0);
}

// half the side, a Gaussian of 24 taps over ten texels of the level before
// source: sterna2018, own, manual 15 "Planar reflection probes"
[shader("fragment")]
float4 fsPlanarBlur(FullOut i) : SV_Target0 {
    float2 uv = i.position.xy / gPush.side;
    float3 sum = float3(0.0, 0.0, 0.0);
    float weight = 0.0;
    for (uint k = 0u; k < 24u; ++k) {
        float at = sqrt((float(k) + 0.5) / 24.0);
        float turn = float(k) * 2.39996323;
        float2 tap = uv + float2(cos(turn), sin(turn)) * (at * 10.0) * gPush.texel;
        float w = exp(-3.0 * at * at);
        sum += min(sample_bindless_level(gPush.source, gPush.sampler, tap, 0.0).rgb, 65000.0) * w;
        weight += w;
    }
    return float4(sum / weight, 1.0);
}
