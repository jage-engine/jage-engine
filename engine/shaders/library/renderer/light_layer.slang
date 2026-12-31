// Mean over a rectangular grid of samples. source: own, manual 07 "Shader arithmetic"
// One level of one layer of the light cookies' or the IES profiles' array, drawn from the texture a lamp names (manual 15).
import bindless;
import post_common;
#include "bindless_ops.slang"

struct LightLayerPush {
    uint source, sampler;  // read at `level`
    uint across, down;     // reads a texel of the target takes
    float width, height;   // the target's level in texels
    float level, pad;
};
ConstantBuffer<LightLayerPush> gPush;

[shader("fragment")]
float4 fsLightLayer(FullscreenOut i) : SV_Target0 {
    float2 corner = i.position.xy - 0.5, side = float2(gPush.width, gPush.height), reads = float2(float(gPush.across), float(gPush.down));
    float sum = 0.0;
    for (uint y = 0u; y < gPush.down; ++y)
        for (uint x = 0u; x < gPush.across; ++x)
            sum += bindless_sample_level(gPush.source, gPush.sampler, (corner + (float2(float(x), float(y)) + 0.5) / reads) / side, gPush.level).r;
    return float4(sum / (reads.x * reads.y), 0.0, 0.0, 1.0);
}
