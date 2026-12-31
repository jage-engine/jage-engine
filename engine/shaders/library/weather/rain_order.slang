// The draw list for the drops of rain (manual 38).
#if !JAGE_BINDLESS_SLOTS
struct OrderPush { uint blocks, pad0, pad1, pad2; };
ConstantBuffer<OrderPush> gPush;
StructuredBuffer<uint> gMasks;
RWStructuredBuffer<uint> gOrderOut;
RWStructuredBuffer<uint4> gDrawOut;
groupshared uint2 sums[128];

// Each lane owns one block. Count earlier groups and scan this group's masks in cell order.
// source: own, manual 38 "Rain"
[shader("compute")]
[numthreads(128, 1, 1)]
void csOrder(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    uint first = group.x * 128u, block = first + lane;
    uint preceding = 0u;
    for (uint b = lane; b < first; b += 128u) preceding += countbits(gMasks[b]);
    uint mask = 0u;
    if (block < gPush.blocks) mask = gMasks[block];
    uint count = countbits(mask);
    sums[lane] = uint2(preceding, count);
    GroupMemoryBarrierWithGroupSync();
    for (uint step = 1u; step < 128u; step <<= 1u) {
        uint2 add = lane >= step ? sums[lane - step] : uint2(0u, 0u);
        GroupMemoryBarrierWithGroupSync();
        sums[lane] += add;
        GroupMemoryBarrierWithGroupSync();
    }
    uint end = sums[127].x + sums[lane].y;
    if (block + 1u == gPush.blocks) {
        gOrderOut[0] = end;
        gDrawOut[0] = uint4(4u, end, 0u, 0u);
        gDrawOut[1] = uint4((end + 31u) / 32u, 1u, 1u, 0u);
    }
    uint dst = 1u + end - count;
    while (mask != 0u) {
        gOrderOut[dst++] = block * 32u + uint(firstbitlow(mask));
        mask &= mask - 1u;
    }
}
#endif
