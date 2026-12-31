// Box averages of the wake channels. source: own, manual 37 "The wake field"

// The wake field's mips (manual 37, "Wakes"): one dispatch a level writes mips 1 to 4, each the 2x2 box average of the one above;
// a group of 8 x 8 threads (64 invocations, ES 3.1 minimum) reduces a 16 x 16 block of mip 0 in groupshared memory.
#if JAGE_GLSL_ES_COMPUTE
#define JAGE_IMAGE_FORMAT(f) [format(f)]
#else
#define JAGE_IMAGE_FORMAT(f)
#endif
Texture2D<float4> gWakeIn;
JAGE_IMAGE_FORMAT("rgba16f") WTexture2D<float4> gWakeOut1;
JAGE_IMAGE_FORMAT("rgba16f") WTexture2D<float4> gWakeOut2;
JAGE_IMAGE_FORMAT("rgba16f") WTexture2D<float4> gWakeOut3;
JAGE_IMAGE_FORMAT("rgba16f") WTexture2D<float4> gWakeOut4;
struct DownPush { uint size; uint pad0; uint pad1; uint pad2; };
ConstantBuffer<DownPush> gPush;
groupshared float4 gTile[8][8];

void store(uint level, uint2 at, float4 v) {
    if (level == 2u) gWakeOut2.Store(at, v);
    else if (level == 3u) gWakeOut3.Store(at, v);
    else gWakeOut4.Store(at, v);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void csWakeMips(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
    int2 p = int2(group.xy * 16u + thread.xy * 2u);
    float4 v = (gWakeIn.Load(int3(p, 0)) + gWakeIn.Load(int3(p + int2(1, 0), 0)) + gWakeIn.Load(int3(p + int2(0, 1), 0)) + gWakeIn.Load(int3(p + int2(1, 1), 0))) * 0.25;
    gWakeOut1.Store(group.xy * 8u + thread.xy, v);
    gTile[thread.y][thread.x] = v;
    for (uint level = 2u, span = 4u; level <= 4u; ++level, span >>= 1u) {
        GroupMemoryBarrierWithGroupSync();
        float4 r = float4(0.0, 0.0, 0.0, 0.0);
        bool active = thread.x < span && thread.y < span;
        if (active) {
            uint2 q = thread.xy * 2u;
            r = (gTile[q.y][q.x] + gTile[q.y][q.x + 1u] + gTile[q.y + 1u][q.x] + gTile[q.y + 1u][q.x + 1u]) * 0.25;
        }
        GroupMemoryBarrierWithGroupSync();
        if (active) {
            gTile[thread.y][thread.x] = r;
            store(level, group.xy * span + thread.xy, r);
        }
    }
}
