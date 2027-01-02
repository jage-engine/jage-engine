// A moving tile's near map (manual 15, "The moving tile"): the nearest and the farthest depth of every 8x8 texels of the shadow atlas.
// source: own, manual 15 "The moving tile"
import bindless;
import post_common;
#include "bindless_ops.slang"

struct ShadowNearPush {
    uint source;
    int top;  // the atlas row the map begins at
    uint pad0;
    uint pad1;
};
ConstantBuffer<ShadowNearPush> gPush;

[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

[shader("fragment")]
float4 fsNear(FullscreenOut i) : SV_Target0 {
    int2 first = int2(i.position.xy) * 8 + int2(0, gPush.top);
    float2 range = float2(1.0, 0.0);
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            float d = bindless_load(gPush.source, int3(first + int2(x, y), 0)).r;
            range = float2(min(range.x, d), max(range.y, d));
        }
    }
    return float4(range, 0.0, 1.0);
}
