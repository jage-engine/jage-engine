// source: own, manual 15 "Temporal anti-aliasing"
// A full-screen feature's reactive value laid over the motion target's a channel (manual 15).
import bindless;
import post_common;
#include "bindless_ops.slang"

struct ReactiveLayPush { uint coverage; uint sampler; uint blended; uint pad0; float4 value; };  // value.x: the pass's reactive value; coverage: the pass's own output when it blends
ConstantBuffer<ReactiveLayPush> gPush;

// Only a is written, blended over what the surface behind left; at most 0.9, as a blended material's value.
[shader("fragment")]
float4 fsLay(FullscreenOut i) : SV_Target0 {
    float coverage = 1.0;
    if (gPush.blended != 0u) coverage = saturate(sample_level(gPush.coverage, gPush.sampler, i.uv, 0.0).a);
    return float4(0.0, 0.0, 0.0, min(saturate(gPush.value.x) * coverage, 0.9));
}
