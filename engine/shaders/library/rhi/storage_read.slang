// source: own, manual 07 "Binding checks"
// Reads textures into a buffer: bindless Load (mode 0), unsigned parameter Load (mode 1), or bindless SampleLevel at texel centres (mode >= 2: sampler = mode - 2).
import bindless;
#include "bindless_ops.slang"

Texture2D<uint4> gUint;
RWStructuredBuffer<float4> gOut;
struct Push { uint width; uint height; uint texture; uint mode; };
ConstantBuffer<Push> gPush;

[shader("compute")]
[numthreads(8, 8, 1)]
void csRead(uint3 id : SV_DispatchThreadID) {
    if (id.x >= gPush.width || id.y >= gPush.height) return;
    const uint i = id.y * gPush.width + id.x;
    if (gPush.mode == 0u) gOut[i] = bindless_load(gPush.texture, int3(id.xy, 0));
    else if (gPush.mode == 1u) gOut[i] = float4(gUint.Load(int3(id.xy, 0)));
    else {
        const float2 uv = (float2(id.xy) + 0.5) / float2(gPush.width, gPush.height);
        gOut[i] = sample_bindless_level(gPush.texture, gPush.mode - 2u, uv, 0.0);
    }
}
