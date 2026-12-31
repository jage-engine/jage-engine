// source: own, manual 15 "The map from above"
// The map from above on a surface (manual 15): how much of the sky the rain and the snow fall from stands open over it.
module overhead;
import common;
import bindless;
#include "bindless_ops.slang"

#if !JAGE_BINDLESS_SLOTS
// the four texels round the corner `at` of the map, in a gather's order; Metal's handles read them one by one (manual 15)
float4 overhead_block(float2 at, float texel) {
#if JAGE_BINDLESS_NATIVE_HANDLES
    const float h = 0.5 * texel;
    return float4(bindless_sample_level(gCamera.overhead_map.x, gCamera.overhead_map.y, at + float2(-h, h), 0.0).r, bindless_sample_level(gCamera.overhead_map.x, gCamera.overhead_map.y, at + float2(h, h), 0.0).r,
                  bindless_sample_level(gCamera.overhead_map.x, gCamera.overhead_map.y, at + float2(h, -h), 0.0).r, bindless_sample_level(gCamera.overhead_map.x, gCamera.overhead_map.y, at + float2(-h, -h), 0.0).r);
#else
    return bindless_gather_red(gCamera.overhead_map.x, gCamera.overhead_map.y, at);
#endif
}

// a surface's place in the map: its texel, its depth and that depth's change a texel, for a slope is no cover of itself
struct OverheadSite { float held; float2 base; float2 f; float depth; float2 rise; float texel; };
OverheadSite overhead_site(float3 position, float3 vertex_normal) {
    OverheadSite o;
    o.held = 0.0; o.base = float2(0.0, 0.0); o.f = float2(0.0, 0.0); o.depth = 0.0; o.rise = float2(0.0, 0.0); o.texel = 0.0;
    if (gCamera.overhead_map.x == kNoOverheadMap) return o;
    float reach = asfloat(gCamera.overhead_map.z);
    float2 away = abs(position.xz - gCamera.position.xz);
    // it ends where the map may, so a map that takes a new place changes nothing in view
    o.held = saturate(5.0 - 5.0 * max(away.x, away.y) / reach);
    if (o.held <= 0.0) return o;
    o.texel = asfloat(gCamera.overhead_map.w);
    float4 at = float4(position, 1.0);
    float2 q = float2(dot(gCamera.overhead[0], at), dot(gCamera.overhead[1], at)) / o.texel - 0.5;
    o.depth = dot(gCamera.overhead[2], at);
    o.base = floor(q);
    o.f = q - o.base;
    // the surface's plane in the map, no steeper than 3 in 1
    float3 u = gCamera.overhead[0].xyz, v = gCamera.overhead[1].xyz, down = gCamera.overhead[2].xyz;
    float across = length(u), along = length(down);
    float2 lean = float2(dot(vertex_normal, u), dot(vertex_normal, v)) / max(across * max(-dot(vertex_normal, down) / along, 0.05), 1e-9);
    o.rise = clamp(lean, -3.0, 3.0) * along / across * o.texel;
    return o;
}
// 1 where the surface lies under nothing, of the four texels from `cell` on
float4 open_block(OverheadSite o, float2 cell) {
    float4 d = o.depth + o.rise.x * (cell.x - o.f.x + float4(0.0, 1.0, 1.0, 0.0)) + o.rise.y * (cell.y - o.f.y + float4(1.0, 1.0, 0.0, 0.0));
    return step(min(d, 1.0), overhead_block((o.base + cell + 1.0) * o.texel, o.texel));
}
#endif

// how much of the sky stands open over a surface, 0 to 1, over about three texels of the map; 1 where there is none
public float overhead_open(float3 position, float3 vertex_normal) {
#if JAGE_BINDLESS_SLOTS
    return 1.0;
#else
    OverheadSite o = overhead_site(position, vertex_normal);
    if (o.held <= 0.0) return 1.0;
    float4 a = open_block(o, float2(-1.0, -1.0)), b = open_block(o, float2(1.0, -1.0)), c = open_block(o, float2(-1.0, 1.0)), d = open_block(o, float2(1.0, 1.0));
    float2 f = o.f, near = 1.0 - f;
    float low = near.y * (near.x * a.w + a.z + b.w + f.x * b.z) + near.x * a.x + a.y + b.x + f.x * b.y;
    float high = near.x * c.w + c.z + d.w + f.x * d.z + f.y * (near.x * c.x + c.y + d.x + f.x * d.y);
    return lerp(1.0, (low + high) / 9.0, o.held);
#endif
}
// the same between the four nearest texels: a quarter of the reads
public float overhead_open_near(float3 position, float3 vertex_normal) {
#if JAGE_BINDLESS_SLOTS
    return 1.0;
#else
    OverheadSite o = overhead_site(position, vertex_normal);
    if (o.held <= 0.0) return 1.0;
    float4 a = open_block(o, float2(0.0, 0.0));
    return lerp(1.0, lerp(lerp(a.w, a.z, o.f.x), lerp(a.x, a.y, o.f.x), o.f.y), o.held);
#endif
}
// where the rain and the snow come from: against the fall the map is drawn along, straight up without one
public float3 overhead_up() {
#if JAGE_BINDLESS_SLOTS
    return float3(0.0, 1.0, 0.0);
#else
    return gCamera.overhead_map.x == kNoOverheadMap ? float3(0.0, 1.0, 0.0) : -normalize(gCamera.overhead[2].xyz);
#endif
}
