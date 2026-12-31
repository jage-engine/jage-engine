// Auto exposure's luminance histogram (manual 15, "Auto exposure"): 64 bins of EV100 from -10 to 22, integer weights and in-bin positions.
import bindless;
#include "bindless_ops.slang"

// csHistogram: each group's 64 weights (sixteenths of a pixel), then its 64 sums of the in-bin position (256ths) times the weight;
// csReduce: the frame's, one group per word. No atomic at all: Slang gives every atomic Device scope, which a Vulkan device lacks.
RWStructuredBuffer<uint> gGroups;
RWStructuredBuffer<uint> gBins;

struct HistogramPush {
    uint source;        // the scene colour, pre-exposed
    uint depth;         // the linear view depth (sky weight below 16), else unused
    uint stride;        // every stride-th pixel along x and y
    uint sky_weight;    // a sky pixel's weight in sixteenths (16: as any pixel)
    float ev_offset;    // log2(luminance) + ev_offset is the pixel's EV100 at middle grey
    float far_depth;    // a view depth at or beyond it is sky
    uint width;
    uint height;
    uint groups_x;      // the histogram's groups along x
    uint groups;        // all of them: what csReduce sums
    uint pad0, pad1;
};
ConstantBuffer<HistogramPush> gPush;

static const uint kBins = 64;
static const uint kSamplesPerThread = 4;  // along x and y: a group of 8 x 8 threads meters 32 x 32 samples
static const float kMinEv = -10.0;
static const float kBinsPerEv = 2.0;

groupshared uint sRow[kBins * 64u];  // [bin][thread]: the thread's weight (low 16 bits) and position sum (high 16 bits)

// source: bolduc2023, own, manual 15 "Auto exposure"
[shader("compute")]
[numthreads(8, 8, 1)]
void csHistogram(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint index : SV_GroupIndex) {
    for (uint b = 0u; b < kBins; ++b) sRow[b * 64u + index] = 0u;
    for (uint k = 0u; k < kSamplesPerThread * kSamplesPerThread; ++k) {
        uint2 sample = group.xy * (8u * kSamplesPerThread) + thread.xy + 8u * uint2(k % kSamplesPerThread, k / kSamplesPerThread);
        uint2 pixel = sample * gPush.stride + gPush.stride / 2u;
        if (pixel.x >= gPush.width || pixel.y >= gPush.height) continue;
        float3 c = bindless_load(gPush.source, int3(int2(pixel), 0)).rgb;
        float y = dot(max(c, 0.0), float3(0.2126729, 0.7151522, 0.0721750));
        uint weight = 16u;
        if (gPush.sky_weight < 16u && bindless_load(gPush.depth, int3(int2(pixel), 0)).r >= gPush.far_depth) weight = gPush.sky_weight;
        float t = y > 0.0 ? (log2(y) + gPush.ev_offset - kMinEv) * kBinsPerEv : 0.0;
        t = clamp(t, 0.0, float(kBins) - 0.001);
        uint bin = uint(t);
        uint position = min(uint((t - float(bin)) * 256.0), 255u);
        sRow[bin * 64u + index] += weight | ((position * weight) << 16u);
    }
    GroupMemoryBarrierWithGroupSync();
    uint weight_sum = 0u, position_sum = 0u;
    for (uint k = 0u; k < 64u; ++k) {
        uint e = sRow[index * 64u + ((k + index) & 63u)];
        weight_sum += e & 0xFFFFu;
        position_sum += e >> 16u;
    }
    uint slot = (group.y * gPush.groups_x + group.x) * (2u * kBins);
    gGroups[slot + index] = weight_sum;
    gGroups[slot + kBins + index] = position_sum;
}

groupshared uint sPart[64];

// source: own, manual 15 "Auto exposure"
[shader("compute")]
[numthreads(64, 1, 1)]
void csReduce(uint3 group : SV_GroupID, uint index : SV_GroupIndex) {
    uint sum = 0u;
    for (uint g = index; g < gPush.groups; g += 64u) sum += gGroups[g * (2u * kBins) + group.x];
    sPart[index] = sum;
    GroupMemoryBarrierWithGroupSync();
    for (uint step = 32u; step > 0u; step >>= 1u) {
        if (index < step) sPart[index] += sPart[index + step];
        GroupMemoryBarrierWithGroupSync();
    }
    if (index == 0u) gBins[group.x] = sPart[0];
}
