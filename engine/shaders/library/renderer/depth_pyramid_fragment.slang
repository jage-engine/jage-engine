// source: own, manual 15 "Depth pyramid"
// Fragment mip-chain depth pyramid (manual 15): copies level 0 and reduces each level by 2x2 min.
import bindless;
import post_common;
#include "bindless_ops.slang"

struct PyramidFragPush {
    uint source;
    uint src_mip;
    uint src_w;
    uint src_h;
    uint dst_w;
    uint dst_h;
    uint pad0;
    uint pad1;
};
ConstantBuffer<PyramidFragPush> gPush;

[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

[shader("fragment")]
float4 fsCopyLevel0(FullscreenOut i) : SV_Target0 {
    int2 p = clamp(int2(i.position.xy), int2(0, 0), int2(max(int(gPush.src_w) - 1, 0), max(int(gPush.src_h) - 1, 0)));
    float z = bindless_load(gPush.source, int3(p, 0)).r;
    return float4(z, 0.0, 0.0, 1.0);
}

[shader("fragment")]
float4 fsReduceLevel(FullscreenOut i) : SV_Target0 {
    int2 dst = int2(i.position.xy);
    int2 src_max = int2(max(int(gPush.src_w) - 1, 0), max(int(gPush.src_h) - 1, 0));
    int2 base = dst * 2;
    int mip = int(gPush.src_mip);
    float lo = bindless_load(gPush.source, int3(min(base, src_max), mip)).r;
    lo = min(lo, bindless_load(gPush.source, int3(min(base + int2(1, 0), src_max), mip)).r);
    lo = min(lo, bindless_load(gPush.source, int3(min(base + int2(0, 1), src_max), mip)).r);
    lo = min(lo, bindless_load(gPush.source, int3(min(base + int2(1, 1), src_max), mip)).r);
    bool odd_x = (gPush.src_w > 1u) && ((gPush.src_w & 1u) != 0u) && (uint(dst.x) + 1u == gPush.dst_w);
    bool odd_y = (gPush.src_h > 1u) && ((gPush.src_h & 1u) != 0u) && (uint(dst.y) + 1u == gPush.dst_h);
    if (odd_x) {
        lo = min(lo, bindless_load(gPush.source, int3(min(base + int2(2, 0), src_max), mip)).r);
        lo = min(lo, bindless_load(gPush.source, int3(min(base + int2(2, 1), src_max), mip)).r);
    }
    if (odd_y) {
        lo = min(lo, bindless_load(gPush.source, int3(min(base + int2(0, 2), src_max), mip)).r);
        lo = min(lo, bindless_load(gPush.source, int3(min(base + int2(1, 2), src_max), mip)).r);
    }
    if (odd_x && odd_y) {
        lo = min(lo, bindless_load(gPush.source, int3(min(base + int2(2, 2), src_max), mip)).r);
    }
    return float4(lo, 0.0, 0.0, 1.0);
}
