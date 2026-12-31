// A ray against the last frame's lit picture (manual 15, "Traced reflections"): the prepass's min depth pyramid, then the hit's lit colour.
// Included after screen_frame.slang with the bindless operators, gDepth, gNormals and gDepthPyramid declared.
struct ScreenRay {
    bool hit;
    float metres;    // the hit's distance along the ray
    float3 radiance; // unexposed
    float3 last;     // the last point of the ray the screen shows in front of every surface
    float sky;       // how sure the screen is that the ray ends in the sky
};

// the lit colour of the surface a ray meets at a pixel, read where that surface stood last frame, over a footprint of `pixels`
// source: own, manual 15 "Traced reflections"
bool screen_lit(int2 px, float3 dir, float3 last, float thickness, float pixels, out float3 value) {
    value = float3(0.0, 0.0, 0.0);
    if ((gScreen.grid.w & kScreenLit) == 0u) return false;
    float z = gDepth.Load(int3(px, 0));
    float3 n = gNormals.Load(int3(px, 0)).xyz, p = screen_point(px, z);
    // the ray meets the surface's front, coming from outside it
    if (dot(n, dir) > -0.02 || dot(n, last - p) < -max(0.002, 0.0015 * z)) return false;
    float4 clip = mul(gScreen.previous, float4(p, 1.0));
    float2 uv = clip_uv(clip);
    if (clip.w <= 0.0 || any(uv < 0.0) || any(uv >= 1.0)) return false;
    float before = previous_depth(p);
    int divider = int(gScreen.lit_shape.x);
    float held = bindless_load(gScreen.lit.x, int3(int2(uv * float2(gScreen.lit_shape.zw)) / divider, 0)).a * gScreen.previous_eye.w;
    if (held <= 0.0 || abs(held - before) > max(0.02, 0.02 * before)) return false;
    uint mip = min(uint(max(0.0, log2(max(1.0, pixels / float(divider))))), gScreen.lit_shape.y - 1u);
    float4 lit;
    if (mip == 0u) lit = bindless_sample_level(gScreen.lit.x, gCamera.env_sampler, uv, 0.0);
    else if (mip == 1u) lit = bindless_sample_level(gScreen.lit.y, gCamera.env_sampler, uv, 0.0);
    else if (mip == 2u) lit = bindless_sample_level(gScreen.lit.z, gCamera.env_sampler, uv, 0.0);
    else lit = bindless_sample_level(gScreen.lit.w, gCamera.env_sampler, uv, 0.0);
    value = lit.rgb / max(gScreen.previous_forward.w, 1e-6);
    return true;
}

// `cone` the footprint's half width a metre, `limit` cells at most, `finest` the pyramid level it settles on
// source: lee2021, own, manual 15 "Traced reflections"
ScreenRay screen_ray(float3 p, float3 n, float3 dir, float z, float reach, float thickness, float cone, uint limit, uint finest) {
    ScreenRay r;
    r.hit = false; r.metres = 0.0; r.radiance = float3(0.0, 0.0, 0.0); r.last = p; r.sky = 0.0;
    float texel = 2.0 * (screen_ortho() ? 1.0 : z) / (float(gScreen.size.y) * gScreen.projection.y);
    float3 begin = p + n * max(max(0.002, 0.0015 * z), 1.5 * texel);
    float z0 = dot(begin - gScreen.eye.xyz, gScreen.forward.xyz), dz = dot(dir, gScreen.forward.xyz);
    float distance = reach;
    if (dz < 0.0) distance = clamp((gScreen.forward.w - z0) / dz, 0.0, distance);
    float3 end = begin + dir * distance;
    float4 c0 = mul(gScreen.view_projection, float4(begin, 1.0)), c1 = mul(gScreen.view_projection, float4(end, 1.0));
    if (c0.w <= 0.0 || c1.w <= 0.0) return r;
    float2 size = float2(gScreen.size.xy);
    float2 pixel = clip_uv(c0) * size, delta = clip_uv(c1) * size - pixel;
    float extent = max(max(abs(delta.x), abs(delta.y)), 1e-3);
    float2 inverse_delta = 1.0 / select(abs(delta) > 1e-6, delta, float2(1e-6, 1e-6));
    float a = float(1u << finest) / extent;  // past the receiver's own cell
    uint level = finest + 1u;
    uint top = min(6u, pyramid_levels(gScreen.pyramid) - 1u);
    for (uint i = 0u; i < limit && a < 1.0; ++i) {
        float2 at = pixel + delta * a;
        if (any(at < 0.0) || any(at >= size)) break;
        float tile = float(1u << level);
        float2 edge = (floor(at / tile) + step(float2(0.0, 0.0), delta)) * tile;
        float2 t = (edge - pixel) * inverse_delta;
        float b = min(1.0, max(a, min(t.x, t.y)) + 0.002 / extent);
        // a share of the screen's segment to metres along the ray
        float ta = a * c0.w / max(1e-6, lerp(c1.w, c0.w, a)) * distance, tb = b * c0.w / max(1e-6, lerp(c1.w, c0.w, b)) * distance;
        float za = z0 + ta * dz, zb = z0 + tb * dz;
        float d = gDepthPyramid[pyramid_min_index(gScreen.pyramid, level, pyramid_cell(gScreen.pyramid, level, int2(at)))];
        if (max(za, zb) < d) {
            r.last = begin + dir * tb;
            a = b;
            level = min(level + 1u, top);
        } else if (level > finest) {
            --level;
        } else {
            float share = abs(zb - za) > 1e-5 ? saturate((d - za) / (zb - za)) : 0.0;
            r.metres = lerp(ta, tb, share);
            float footprint = cone * r.metres * float(gScreen.size.y) * gScreen.projection.y / max(1e-3, screen_ortho() ? 1.0 : d);
            r.hit = min(za, zb) <= d * 1.01 + thickness && screen_lit(int2(at), dir, r.last, thickness, footprint, r.radiance);
            return r;
        }
    }
    // in front of every surface to its end, and the pixel it runs towards shows the sky; less sure at the screen's edge, where the picture stops
    float4 far = mul(gScreen.view_projection, float4(dir, 0.0));
    if (a >= 1.0 && far.w > 1e-4 && !screen_ortho()) {
        float2 uv = clip_uv(far), edge = min(uv, 1.0 - uv);
        if (all(edge > 0.0) && screen_sky(gDepth.Load(int3(int2(uv * size), 0)))) r.sky = smoothstep(0.0, 0.05, min(edge.x, edge.y));
    }
    return r;
}
