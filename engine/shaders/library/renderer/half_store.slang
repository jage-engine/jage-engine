// source: xxhash-spec, wellons2018, own, manual 15 "The resolve"

// `c` rounded to a half float's step, down or up by the noise of a pixel and a frame. A store cuts the rest off: a history that takes a
// small share of every frame would hold that share back and drift down (manual 15)
float3 rounded_by_noise(float3 c, int2 p, uint frame) {
    uint h = uint(p.x) * 0x9E3779B1u ^ (uint(p.y) + 0x7F4A7C15u) * 0x85EBCA77u ^ frame * 0xC2B2AE3Du;
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
    float noise = float(h & 0xFFFFu) / 65536.0;
    // Subtract ten from the binary exponent so the half step is an exact power of two.
    uint3 exponent = asuint(max(c, 1e-6)) & 0x7F800000u;
    float3 step = asfloat(exponent - (10u << 23));
    return floor(c / step + noise) * step;
}
