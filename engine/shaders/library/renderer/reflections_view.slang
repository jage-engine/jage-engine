// source: own, manual 15 "Traced reflections"
// The reflections' debug views (manual 15, "Traced reflections"): 46 the light the rays brought, 47 where they ended, 48 the frames a texel gathered.
import bindless;
#include "bindless_ops.slang"
struct Push { uint light, shape, mode, divider; float exposure, pad0, pad1, pad2; };
ConstantBuffer<Push> gPush;

[shader("fragment")]
float4 fsReflectionsView(float4 position : SV_Position) : SV_Target {
    int3 at = int3(int2(position.xy) / int(gPush.divider), 0);
    if (gPush.mode == 48u) { float n = bindless_load(gPush.shape, at).g / 32.0; return float4(n, n, n, 1.0); }
    return float4(bindless_load(gPush.light, at).rgb * gPush.exposure, 1.0);
}

// the water's lost rays over its screen reflection, premultiplied (csTraceGlass)
[shader("fragment")]
float4 fsReflectionsFill(float4 position : SV_Position) : SV_Target { return bindless_load(gPush.light, int3(int2(position.xy), 0)); }
