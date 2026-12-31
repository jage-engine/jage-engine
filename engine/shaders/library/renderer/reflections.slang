// The reflections' trace (manual 15, "Traced reflections"): one ray a texel over the lobe, the screen first, then the scene clipmap.
import common;
import lighting;
import bindless;
import bindless_volume;
import octahedral;
import jage_gi_geometry;
import depth_pyramid;
#include "bindless_ops.slang"
#include "screen_frame.slang"
#include "reflections_common.slang"
#include "scene_clipmap_common.slang"
#define JAGE_CLIPMAP_BOXES 1
#define JAGE_CLIPMAP_HIT 1
#define JAGE_CLIPMAP_BOUNCE (gReflect.probes.z != 0u)
#include "scene_clipmap_march.slang"
#include "scene_clipmap_ray.slang"

Texture2D<float> gDepth;
Texture2D<float4> gNormals;
StructuredBuffer<float> gDepthPyramid;
JAGE_RGBA16F WTexture2D<float4> gOut;  // the light the ray brings, unexposed, times its share; the share; the probes and the sky fill the rest
#if REFLECTIONS_SURFACE
JAGE_RG16F WTexture2D<float2> gShape;  // the surface's eye depth over the far plane
#else
JAGE_RGBA16F WTexture2D<float4> gRay;  // the ray to its hit in metres, the density it was drawn with; -1 where the square's ray serves, 0 where nothing is traced
#endif
#include "screen_ray.slang"

// source: frisch2025, own, manual 15 "Traced reflections"
float2 noise_pair(uint2 texel) {
    float2 b = float2(bindless_load(gScreen.grid.z, int3(texel & 63u, 0)).r, bindless_load(gScreen.grid.z, int3((texel + uint2(37u, 17u)) & 63u, 0)).r);
    // a rank-1 sequence of the plastic number over the frames since the last cut
    return frac(b * (255.0 / 256.0) + 0.5 / 256.0 + float(gScreen.grid.y & 1023u) * float2(0.7548776662, 0.5698402910));
}
// a half vector among the visible normals of GGX by the reflected view's spherical cap (Dupuy and Benyoub 2023)
// source: dupuy2023
float3 visible_normal(float3 view, float alpha, float2 u) {
    float3 w = normalize(float3(view.xy * alpha, view.z));
    float phi = 6.28318531 * u.x;
    float z = (1.0 - u.y) * (1.0 + w.z) - w.z;
    float s = sqrt(saturate(1.0 - z * z));
    float3 h = float3(s * cos(phi), s * sin(phi), z) + w;
    return normalize(float3(h.xy * alpha, max(h.z, 1e-6)));
}
// how much of the surface's glossy light the probes' boxes give, as the forward pass blends them
// source: unity2026-probes, own, manual 15 "Probe roughness"
float probe_cover(Reflector s, float2 pixel, out float mirror) {
    mirror = 0.0;
    if (gReflect.probes.y == 0u) return 0.0;
    if (gReflect.probes.x == 0u) return 1.0;
    float3 p = s.position, r = reflect(-s.view, s.normal);
    float mip = roughness_to_mip(s.roughness);
    uint list = cluster_index(pixel, s.z) * (kMaxProbesPerCluster + 1u);
    uint count = min(gClusterProbes[list], kMaxProbesPerCluster);
    float covered = 0.0;
    for (uint k = 0u; k < count && covered < kProbeCoverage; ++k) {
        ProbeData b = gProbes[probe_inside(gClusterProbes[list + 1u + k])];
        float3 x = p;
        bool planar = b.box_min.w < 0.0;
        if (planar || (gCamera.probe_flags & 4u) != 0u) {
            float3 centre = 0.5 * (b.box_min.xyz + b.box_max.xyz);
            x = rotate_by_quat(b.rotation, p - centre) + centre;
        }
        float3 inside = min(x - b.box_min.xyz, b.box_max.xyz - x);
        float w = min(saturate(min(inside.x, min(inside.y, inside.z)) / b.box_max.w), 1.0 - covered);
        float2 uv;
        if (planar) w *= planar_lookup(r, b.mip_scale_offset[4], b.mip_scale_offset[5], b.mip_scale_offset[6], mip, uv);
        covered += w;
        if (planar) mirror += w;
    }
    return covered;
}
// what `metres` of the frame's medium after `from` leave of the light from the hit, and what they add, unexposed
// source: own, manual 15 "Traced reflections"
float3 through_air(float3 light, float3 from, float3 dir, float metres) {
    float3 keep, add;
    fog_terms_from(from, dir, metres, keep, add);
    if (fog_mixes_in_display()) return fog_display_decode(fog_display_encode(light * gCamera.position.w) * keep + add) / gCamera.position.w;
    return light * keep + add / gCamera.position.w;
}
// the light of a hit at the surface, and at the camera where `behind` metres of air lie between the two
// source: own, manual 15 "Traced reflections"
float3 arriving(float3 light, Reflector s, float3 dir, float metres, float behind) {
    if (behind <= 0.0 || gCamera.fog_mode != 4u) return through_air(light, s.position, dir, metres + behind);
    return through_air(through_air(light, s.position, dir, metres), gScreen.eye.xyz, -s.view, behind);
}

// the clipmap march's steps, 0 without a level; an entry point reads each block before it branches (manual 07, "Uniform blocks and loops")
// source: own, manual 07 "Uniform blocks behind a loop"
uint march_steps() { return gReflect.steps.y * min(gFrame.dims.z, 1u); }

struct Traced { float4 light; float metres; float3 source; };
// one ray from a surface: the screen where `screen`, the scene clipmap in `march` steps, the probes and the sky; `behind` metres of air before it
// source: own, manual 15 "Traced reflections"
Traced trace(Reflector s, float3 dir, float cone, float2 pixel, bool screen, float behind, uint march) {
    Traced t;
    t.light = float4(0.0, 0.0, 0.0, 0.0);
    t.metres = 1000.0;
    t.source = float3(0.1, 0.1, 0.9);  // debug view 47: the probes and the sky blue, the screen green, the clipmap red
    // a placed mirror shows the scene better than a ray finds it
    float mirror;
    float cover = probe_cover(s, pixel, mirror);
    if (mirror >= kProbeCoverage) return t;
    ScreenRay ray;
    ray.hit = false; ray.metres = 0.0; ray.radiance = float3(0.0, 0.0, 0.0); ray.last = s.position; ray.sky = 0.0;
    if (screen) ray = screen_ray(s.position, s.normal, dir, s.z, gReflect.lobe.z, gReflect.lobe.w, cone, gReflect.steps.x, gScreen.grid.x == 1u ? 0u : 1u);
    if (ray.hit) {
        t.source = float3(0.1, 0.8, 0.1);
        t.metres = ray.metres;
        t.light = float4(arriving(ray.radiance, s, dir, t.metres, behind), 1.0);
    } else {
        // a smooth surface inside a probe's box keeps the probe: the cells are coarser than what it mirrors
        WorldRay w;
        w.outcome = kWorldUnresolved; w.metres = 0.0; w.radiance = float3(0.0, 0.0, 0.0);
        if (march != 0u) w = world_ray(s.position + gScreen.anchor.xyz, s.normal, dir, ray.last + gScreen.anchor.xyz, int(march));
        if (w.outcome == kWorldHit) {
            t.source = float3(0.9, 0.2, 0.1);
            t.metres = w.metres;
            t.light = float4(arriving(w.radiance, s, dir, t.metres, behind), 1.0) * (1.0 - cover * (1.0 - smoothstep(0.2, 0.4, s.roughness)));
        } else if (w.outcome == kWorldEscaped && screen) {
            t.light = float4(environment_reflection(dir, 0.5 * s.roughness), 1.0) * (1.0 - cover);
        } else if (w.outcome == kWorldCrevice) {
            t.light = float4(0.0, 0.0, 0.0, 1.0 - cover);
        } else if (ray.sky > 0.0) {
            t.light = float4(environment_reflection(dir, 0.5 * s.roughness), 1.0) * ((1.0 - cover) * ray.sky);
        }
    }
    t.light *= 1.0 - mirror;
    return t;
}

#if !REFLECTIONS_SURFACE
// A mirror's surface under another point of its pixel, `offset` pixels from the centre, so the history gathers the whole pixel
// instead of one ray; the surface goes on as its plane and its neighbours' normals say.

// source: own, manual 15 "Traced reflections"
void move_in_pixel(inout Reflector s, int2 px, float2 offset) {
    float3 beside = screen_point_of(float2(px) + 0.5 + offset, s.z, gScreen.projection, gScreen.world);
    float3 from = screen_ortho() ? beside - gScreen.forward.xyz * s.z : gScreen.eye.xyz;
    float3 way = normalize(beside - from);
    float steep = dot(way, s.normal);
    if (steep > -0.01) return;
    float3 at = from + way * (dot(s.position - from, s.normal) / steep);
    float z = dot(at - gScreen.eye.xyz, gScreen.forward.xyz);
    if (abs(z - s.z) > 0.1 * s.z) return;
    float3 bent = s.normal;
    int2 last = int2(gScreen.size.xy) - 1;
    for (uint axis = 0u; axis < 2u; ++axis) {
        float along = axis == 0u ? offset.x : offset.y;
        int2 q = px + (axis == 0u ? int2(along < 0.0 ? -1 : 1, 0) : int2(0, along < 0.0 ? -1 : 1));
        if (any(q < 0) || any(q > last)) continue;
        Reflector n = reflector(q, gDepth.Load(int3(q, 0)), gNormals.Load(int3(q, 0)));
        if (n.traced && n.roughness < kMirror && abs(dot(n.position - s.position, s.normal)) < 0.02 * s.z) bent += (n.normal - s.normal) * abs(along);
    }
    s.position = at;
    s.z = z;
    s.normal = normalize(bent);
    s.view = -way;
}
// source: dupuy2023, own, manual 15 "Traced reflections"
void trace_texel<let SHARED : bool>(uint3 id) {
    const uint march = march_steps();
    const float exposure = gCamera.position.w;
    const uint side = SHARED ? 1u << id.z : 1u;
    if (any(side * id.xy >= gScreen.size.zw)) return;
    const uint2 at = side == 1u ? id.xy : uint2(ray_texel(int2(id.xy), side));
    int2 px = source_pixel(int2(at));
    float z = gDepth.Load(int3(px, 0));
    Reflector s = reflector(px, z, gNormals.Load(int3(px, 0)));
    const uint own = SHARED ? ray_side(s.roughness) : 1u;
    if (!s.traced || own != side) {
        // the layer of the texel's own square writes its ray
        if (SHARED && (side != 1u || (s.traced && all(int2(at) == ray_texel(int2(at / own), own))))) return;
        gOut.Store(at, float4(0.0, 0.0, 0.0, 0.0));
        gRay.Store(at, float4(0.0, 0.0, 0.0, SHARED && s.traced ? -1.0 : 0.0));
        return;
    }
    if (s.roughness < kMirror) move_in_pixel(s, px, noise_pair(at) - 0.5);
    float3 dir = reflect(-s.view, s.normal);
    float density = 1.0, cone = 0.0;
    if (s.roughness >= kMirror) {
        float side = s.normal.z >= 0.0 ? 1.0 : -1.0;
        float a = -1.0 / (side + s.normal.z), b = s.normal.x * s.normal.y * a;
        float3 tx = float3(1.0 + side * s.normal.x * s.normal.x * a, side * b, -side * s.normal.x), ty = float3(b, side + s.normal.y * s.normal.y * a, -s.normal.y);
        float3 view = float3(dot(s.view, tx), dot(s.view, ty), dot(s.view, s.normal));
        float alpha = ggx_alpha(s.roughness);
        float3 h = visible_normal(view, alpha, noise_pair(at / own));
        float3 l = reflect(-view, h);
        if (l.z <= 0.0) l.z = max(-l.z, 1e-3);
        dir = normalize(tx * l.x + ty * l.y + s.normal * l.z);
        float a2 = alpha * alpha, q = h.z * h.z * (a2 - 1.0) + 1.0;
        density = max(a2 / (3.14159265 * q * q) / (2.0 * (view.z + sqrt(a2 + (1.0 - a2) * view.z * view.z))), 1e-4);
        cone = 0.25 * alpha;
    }
    Traced t = trace(s, dir, cone, float2(px) + 0.5, true, 0.0, march);
    if (gReflect.steps.w == 47u) t.light = float4(t.source / exposure, 1.0);
    gOut.Store(at, float4(clamp(t.light.rgb, 0.0, 65504.0), t.light.a));
    gRay.Store(at, float4(dir * clamp(t.metres, 1e-3, 1000.0), density));
}

// The second layer traces the rays of 8 x 8 squares.
[shader("compute")]
[numthreads(8, 8, 2)]
void csTrace(uint3 id : SV_DispatchThreadID) { trace_texel<true>(id); }  // source: own, manual 15 "Traced reflections"

[shader("compute")]
[numthreads(8, 8, 1)]
void csTraceHalf(uint3 id : SV_DispatchThreadID) { trace_texel<false>(id); }  // source: own, manual 15 "Traced reflections"
#endif
