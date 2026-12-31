// Convert device depth and the responsive mask for XeSS.
import bindless;
#include "bindless_ops.slang"

[format("r32f")] RWTexture2D<float> gDeviceDepth;
[format("r8")] RWTexture2D<float> gResponsive;
struct XessInputsPush {
    uint source, auxiliary, width, height;
    float c, e, far_plane, pad;
};
ConstantBuffer<XessInputsPush> gPush;

// source: intel2026, own, manual 15 "Upscalers"
[shader("compute")]
[numthreads(8, 8, 1)]
void csMain(uint3 id: SV_DispatchThreadID) {
    if (id.x >= gPush.width || id.y >= gPush.height) return;
    int2 p = int2(id.xy);
    float view = bindless_load(gPush.source, int3(p, 0)).r;
    view = view > 0.0 ? view : gPush.far_plane;
    gDeviceDepth[id.xy] = saturate(gPush.c + gPush.e / view);
    float reactive = bindless_load(gPush.auxiliary, int3(p, 0)).a;
    gResponsive[id.xy] = reactive > 1.0 ? 0.9 : saturate(reactive);  // above 1: a drop of the rain
}

[format("rgba16f")] RWTexture2D<float4> gFallback;

// source: own, manual 15 "Upscalers"
[shader("compute")]
[numthreads(8, 8, 1)]
void csFallback(uint3 id: SV_DispatchThreadID) {
    if (id.x >= gPush.width || id.y >= gPush.height) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(gPush.width, gPush.height);
    gFallback[id.xy] = bindless_sample_level(gPush.source, gPush.auxiliary, uv, 0.0);
}
