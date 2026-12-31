// The ocean's fragment form (manual 37): a large cascade's mip 0 as the CPU sampler's modes summed at
// each texel's lattice point (its mips are box_mips.slang's).
import records;

static const float kTurn = 6.28318530717958647692;

// per mode two records: (m and n as two 16-bit halves, the phase's real and imaginary part, 0), then (kx, kz, ux, uz)
#if JAGE_RECORD_TEXTURES
[vk::binding(7, 2)] StructuredBuffer<uint4> gModes;
#define mode_at(i) record_load4(7u, (i) * 16u)
#else
StructuredBuffer<uint4> gModes;
#define mode_at(i) gModes[i]
#endif

struct ModePush {
    uint scale;         // lattice steps a texel: 256 over the table size
    uint first;         // the cascade's first mode
    uint count;
    uint pad;
    float choppiness;
    float pad1;
    float pad2;
    float pad3;
};
ConstantBuffer<ModePush> gPush;

// source: own, manual 37 "Rendering"
[shader("vertex")]
float4 vsModeSum(uint v : SV_VertexID) : SV_Position {
    float2 p = float2(float((v << 1u) & 2u), float(v & 2u));
    return float4(p * 2.0 - 1.0, 0.0, 1.0);
}

// what csUnpack writes: (chop dx, height, chop dz, foam) and (x slope, z slope, chop dxx, chop dzz); no foam without its history
struct ModeTargets { float4 displacement : SV_Target0; float4 derivatives : SV_Target1; };

// source: tessendorf2001, own, manual 37 "The sampler"
[shader("fragment")]
ModeTargets fsModeSum(float4 position : SV_Position) {
    uint i = uint(position.x) * gPush.scale, j = uint(position.y) * gPush.scale;
    float h = 0.0, dx = 0.0, dz = 0.0, sx = 0.0, sz = 0.0, dxx = 0.0, dzz = 0.0;
    for (uint k = 0u; k < gPush.count; ++k) {
        uint4 a = mode_at((gPush.first + k) * 2u);
        float4 b = asfloat(mode_at((gPush.first + k) * 2u + 1u));
        uint q = ((a.x & 0xFFFFu) * i + (a.x >> 16u) * j) & 255u;
        float s, c;
        sincos(float(q) * (kTurn / 256.0), s, c);
        float hr = asfloat(a.y), hi = asfloat(a.z);
        float zr = hr * c - hi * s, zi = hr * s + hi * c;
        h += zr;
        dx += b.z * zi;
        dz += b.w * zi;
        sx -= b.x * zi;
        sz -= b.y * zi;
        dxx += b.z * b.x * zr;
        dzz += b.w * b.y * zr;
    }
    float l = gPush.choppiness;
    ModeTargets o;
    o.displacement = float4(l * dx, h, l * dz, 0.0);
    o.derivatives = float4(sx, sz, l * dxx, l * dzz);
    return o;
}
