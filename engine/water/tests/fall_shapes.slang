// The waterfall's patterns as the drawn water has them, called on the CPU by test_fall_shapes.cpp.
import cell_hash;
import shader_clock;
// as water_surface.slang has it
float foam_noise(float2 p, uint2 shift) {
    float2 floored = floor(p), f = p - floored;
    uint2 i = uint2(int2(floored)) + shift;
    f = f * f * (3.0 - 2.0 * f);
    float a = hash_cell(i, 0x51u), b = hash_cell(i + uint2(1u, 0u), 0x51u), c = hash_cell(i + uint2(0u, 1u), 0x51u), d = hash_cell(i + uint2(1u, 1u), 0x51u);
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}
#include "water_fall_shapes.slang"

static const float2 kSharp = float2(1e-4, 1e-4);
float4 clock_at(float seconds) { return float4(0.0, 0.0, 0.0, seconds); }
// kind 0: the strands, a band 0.17 m wide and 2.4 m long; 1: the great clumps, 0.85 m by 2.4 m
export __extern_cpp float fall_pattern(int kind, float across, float age, float speed, float seconds) {
    Pace p = pace_of(clock_at(seconds), speed, 2.4);
    return kind == 0 ? fall_band(float2(across, age), speed, 0.17, p, kSharp, 13u).x : fall_clumps(float2(across, age), 0.85, p, kSharp, 19u);
}
// the sheet at a place: 0 how much of it is one film, 1 how white it is, 2 how far it has come apart
export __extern_cpp float fall_sheet(int what, float across, float age, float speed, float discharge, float breaks, float seconds) {
    Falling f = { breaks, 0.25, 7u, clock_at(seconds) };
    if (what == 2) return parted_at(breaks, discharge / speed);
    Sheet s = sheet_at<false>(f, float4(across, age, 3.0, 0.0), speed, discharge / speed, 1u, kSharp);
    return what == 0 ? s.film : s.white;
}
// how much a layer of the sheet hides where a pixel spans `pixel` metres across and down
export __extern_cpp float fall_cover(int layer, float across, float age, float speed, float discharge, float breaks, float seconds, float pixel) {
    Falling f = { breaks, 0.25, 7u, clock_at(seconds) };
    return sheet_at<false>(f, float4(across, age, 3.0, 0.0), speed, discharge / speed, uint(layer), float2(pixel, pixel)).cover;
}
// a piece of the spray `kind` at its highest and its largest over all the pieces and a while: metres over the landing, half its height
export __extern_cpp float fall_piece(int kind, int what, float energy, float hit) {
    Foot f;
    f.landing = float3(0.0, 0.0, 0.0); f.across = float3(1.0, 0.0, 0.0); f.along = float3(0.0, 0.0, 1.0); f.edge = float3(0.0, 100.0, 0.0);
    for (uint k = 0u; k < 4u; ++k) f.ledges[k] = float4(0.0, 0.0, 0.0, 0.0);
    f.width = 6.0; f.hit = hit; f.energy = energy; f.spray = 1.0; f.mist = 1.0; f.wind = float2(0.0, 0.0); f.seed = 3u;
    float most = 0.0;
    for (int n = 0; n < 60; ++n) {
        f.clock = clock_at(0.11 * float(n));
        for (uint i = 0u; i < 64u; ++i) {
            Piece p = piece_at(f, i, uint(kind), 0.0);
            if (p.cover > 0.02) most = max(most, what == 0 ? p.place.y : p.size.y);
        }
    }
    return most;
}
// the kind a piece's mark still names after it came through a triangle `off` of itself wrong, and its last picture
export __extern_cpp float fall_mark(int kind, int what, float off) { const float mark = kMarks[kind] * (1.0 + off); return what == 0 ? float(kind_of(mark)) : last_picture(mark); }
// drops, a cell to each unit; `pixels` of a cell a pixel spans
export __extern_cpp float fall_drops_at(float x, float y, float many, float pixels) { return drops_in(float2(x, y), uint2(5u, 9u), many, pixels); }
// the pool under a fall of 28 m, `x` metres across and `y` along from the landing: 0 its foam, 1 the bubbles below it
export __extern_cpp float fall_pool(int what, int low, float x, float y, float seconds, float pixels) {
    const float2 q = float2(x, y), still = float2(0.0, 0.0), run_out = float2(9.0, 0.0);
    Boil b = low != 0 ? boil_at<true>(q, 6.0, 23.0, 12.6, still, run_out, 1.0, 7u, clock_at(seconds), pixels) : boil_at<false>(q, 6.0, 23.0, 12.6, still, run_out, 1.0, 7u, clock_at(seconds), pixels);
    return what == 0 ? b.cover : b.milk;
}
// how deep a place lies in the cloud of a fall 6 m wide towards a sun over the pool, 45 degrees high
export __extern_cpp float fall_shade(float x, float y, float z, float high) { return cloud_depth(float3(x, y, z), float3(1.0, 0.0, 0.0), float3(0.0, 0.0, 1.0), 6.0, high, normalize(float3(0.0, 1.0, 1.0))); }

export __extern_cpp float fall_transmission(float cover, float count, float weight, float fade) {
    return pow(1.0 - merged_cover(cover, weight * fade), count);
}
