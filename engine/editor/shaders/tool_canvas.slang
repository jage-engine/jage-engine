// The smaller levels of a canvas's tiles: each texel the mean of four of the level before, four levels a dispatch.
// source: own, manual 14 "Tool canvas"
RWStructuredBuffer<uint> gWork;

// a level in gWork: its first byte, bytes a row, texels across and down
struct LevelsPush {
    uint4 source;
    uint4 made[4];
    uint format, levels, pad0, pad1;
};
ConstantBuffer<LevelsPush> gPush;

// ToolCanvas's kTexels
static const uint kR8 = 0u, kRG8 = 1u, kRGBA8 = 2u, kRGBA8Srgb = 3u, kR16 = 4u, kRGBA16 = 5u, kR16F = 6u, kRGBA16F = 7u;

groupshared float4 gTexels[64];

uint texel_bytes() {
    switch (gPush.format) {
        case kR8: return 1u;
        case kRG8: case kR16: case kR16F: return 2u;
        case kRGBA16: case kRGBA16F: return 8u;
        default: return 4u;
    }
}

// source: IEC 61966-2-1
float3 to_linear(float3 c) { return select(c <= 0.04045f, c / 12.92f, pow((c + 0.055f) / 1.055f, 2.4f)); }
float3 to_srgb(float3 c) { return select(c <= 0.0031308f, c * 12.92f, 1.055f * pow(max(c, 0.0031308f), 1.0f / 2.4f) - 0.055f); }

float4 bytes4(uint w) { return float4(float(w & 255u), float((w >> 8u) & 255u), float((w >> 16u) & 255u), float(w >> 24u)) / 255.0f; }
uint4 quantised(float4 v, float top) { return uint4(saturate(v) * top + 0.5f); }

float4 load_texel(uint2 at) {
    const uint first = gPush.source.x + at.y * gPush.source.y + at.x * texel_bytes();
    const uint word = gWork[first >> 2u], low = word >> ((first & 3u) * 8u);
    switch (gPush.format) {
        case kR8: return float4(float(low & 255u) / 255.0f, 0.0f, 0.0f, 0.0f);
        case kRG8: return float4(float(low & 255u) / 255.0f, float((low >> 8u) & 255u) / 255.0f, 0.0f, 0.0f);
        case kR16: return float4(float(low & 65535u) / 65535.0f, 0.0f, 0.0f, 0.0f);
        case kR16F: return float4(f16tof32(low & 65535u), 0.0f, 0.0f, 0.0f);
        case kRGBA16: {
            const uint high = gWork[(first >> 2u) + 1u];
            return float4(float(word & 65535u), float(word >> 16u), float(high & 65535u), float(high >> 16u)) / 65535.0f;
        }
        case kRGBA16F: {
            const uint high = gWork[(first >> 2u) + 1u];
            return float4(f16tof32(word & 65535u), f16tof32(word >> 16u), f16tof32(high & 65535u), f16tof32(high >> 16u));
        }
        case kRGBA8Srgb: { const float4 c = bytes4(word); return float4(to_linear(c.rgb), c.a); }
        default: return bytes4(word);
    }
}

// Part of a word: its neighbours belong to other threads.
void put(uint first, uint bits, uint mask) {
    const uint shift = (first & 3u) * 8u;
    InterlockedAnd(gWork[first >> 2u], ~(mask << shift));
    InterlockedOr(gWork[first >> 2u], bits << shift);
}

void store_texel(uint4 level, uint2 at, float4 v) {
    if (at.x >= level.z || at.y >= level.w) return;
    const uint first = level.x + at.y * level.y + at.x * texel_bytes();
    switch (gPush.format) {
        case kR8: put(first, quantised(v, 255.0f).x, 255u); return;
        case kRG8: { const uint4 q = quantised(v, 255.0f); put(first, q.x | (q.y << 8u), 65535u); return; }
        case kR16: put(first, quantised(v, 65535.0f).x, 65535u); return;
        case kR16F: put(first, f32tof16(v.x), 65535u); return;
        case kRGBA16: {
            const uint4 q = quantised(v, 65535.0f);
            gWork[first >> 2u] = q.x | (q.y << 16u);
            gWork[(first >> 2u) + 1u] = q.z | (q.w << 16u);
            return;
        }
        case kRGBA16F:
            gWork[first >> 2u] = f32tof16(v.x) | (f32tof16(v.y) << 16u);
            gWork[(first >> 2u) + 1u] = f32tof16(v.z) | (f32tof16(v.w) << 16u);
            return;
        default: {
            const uint4 q = quantised(gPush.format == kRGBA8Srgb ? float4(to_srgb(saturate(v.rgb)), v.a) : v, 255.0f);
            gWork[first >> 2u] = q.x | (q.y << 8u) | (q.z << 16u) | (q.w << 24u);
            return;
        }
    }
}

// The last row or column of an odd size is left out; a level one texel wide reads that texel twice.
[shader("compute")]
[numthreads(8, 8, 1)]
void csLevels(uint3 id : SV_DispatchThreadID, uint3 cell : SV_GroupThreadID) {
    const uint2 last = gPush.source.zw - 1u, a = min(id.xy * 2u, last), b = min(id.xy * 2u + 1u, last);
    const uint own = cell.y * 8u + cell.x;
    float4 mean = (load_texel(a) + load_texel(uint2(b.x, a.y)) + load_texel(uint2(a.x, b.y)) + load_texel(b)) * 0.25f;
    store_texel(gPush.made[0], id.xy, mean);
    gTexels[own] = mean;
    [unroll]
    for (uint level = 1u; level < 4u; ++level) {
        GroupMemoryBarrierWithGroupSync();
        const uint apart = 1u << (level - 1u), mask = (apart << 1u) - 1u;
        if (level < gPush.levels && (cell.x & mask) == 0u && (cell.y & mask) == 0u) {
            const uint2 before = gPush.made[level - 1u].zw, at = id.xy >> (level - 1u);
            const uint right = at.x + 1u < before.x ? apart : 0u, down = at.y + 1u < before.y ? apart * 8u : 0u;
            mean = (gTexels[own] + gTexels[own + right] + gTexels[own + down] + gTexels[own + right + down]) * 0.25f;
            gTexels[own] = mean;
            store_texel(gPush.made[level], id.xy >> level, mean);
        }
    }
}
