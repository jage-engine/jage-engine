// Screen-space contact shadows (manual 15): thickness-aware short ray march against prepass depth with temporal clamping.
import bindless;
import post_common;
#include "bindless_ops.slang"

struct ContactShadowParams {
    float4 top_left, x_extent, y_extent, z_extent;  // camera-relative near-plane frame in world orientation
    float4 cur_row0, cur_row1, cur_row3;            // current projection * view_rotation rows 0, 1, 3
    float4 view_forward;                            // xyz camera forward in world orientation (eye depth = dot(view_forward.xyz, pos)), w near plane
    float4 prev_row0, prev_row1, prev_row3;         // previous frame clip x, y, w of a camera-relative position (perspective)
    float4 proj;                                    // x 1 / near, y 1 / far, z orthographic, w far
    float4 source;                                  // prepass width, height, 1 / width, 1 / height
    float4 march;                                   // x world length, y thickness, z steps, w edge fade margin
    float4 temporal;                                // x new-frame blend weight, y depth tolerance, z history mode, w jitter phase
    float4 main_dir;                                // xyz unit vector toward main directional light, w 1 when active
    float4 local_pos[4];                            // xyz camera-relative local light position, w range
    float4 local_dir[4];                            // xyz spot light axis, w cos_outer (-2 for point lights)
    uint4 local_info;                               // x active local light count (0..4)
    float4 still;                                   // x the still frame's fade weight toward its still mean, y the moving cycle's frame, z 1 when the still targets hold that cycle
};
ConstantBuffer<ContactShadowParams> gParams;

struct ContactShadowPush {
    uint depth;
    uint normals;
    uint input;
    uint history;
    uint point_sampler;
    uint still;
    uint pad1;
    uint pad2;
};
ConstantBuffer<ContactShadowPush> gPush;

// source: own, manual 15 "Contact shadows"
[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

// source: own, manual 15 "Contact shadows"
bool orthographic() { return gParams.proj.z > 0.5; }
// source: own, manual 15 "Contact shadows"
bool is_sky(float eye) { return eye >= gParams.proj.w * 0.9999; }
// source: own, manual 15 "Contact shadows"
float depth_scale(float eye) { return orthographic() ? length(gParams.y_extent.xyz) : eye; }
// source: own, manual 15 "Contact shadows"
int2 source_size() { return int2(gParams.source.xy); }

// source: own, manual 15 "Contact shadows"
float prepass_depth(int2 p) {
    return bindless_load(gPush.depth, int3(clamp(p, int2(0, 0), source_size() - 1), 0)).r;
}
// source: own, manual 15 "Contact shadows"
float3 prepass_normal(int2 p) {
    return bindless_load(gPush.normals, int3(clamp(p, int2(0, 0), source_size() - 1), 0)).xyz;
}

// View ray at eye depth (source: own, manual 15 "Contact shadows")
float3 view_position(float2 uv, float eye) {
    float3 on_plane = gParams.top_left.xyz + uv.x * gParams.x_extent.xyz + uv.y * gParams.y_extent.xyz;
    if (orthographic()) return on_plane + gParams.z_extent.xyz * (eye * gParams.proj.y);
    return on_plane * (eye * gParams.proj.x);
}

// Interleaved gradient noise (Jimenez 2014).
// source: jimenez2014
float gradient_noise(float2 pixel) {
    return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))));
}

// source: own, manual 15 "Contact shadows"
bool project_current(float3 p, out float2 uv, out float ray_eye) {
    ray_eye = dot(gParams.view_forward.xyz, p);
    if (ray_eye <= gParams.view_forward.w) { uv = float2(-1.0, -1.0); return false; }
    float4 h = float4(p, 1.0);
    float cw = dot(gParams.cur_row3, h);
    if (cw <= 1e-5) { uv = float2(-1.0, -1.0); return false; }
    float2 ndc = float2(dot(gParams.cur_row0, h), dot(gParams.cur_row1, h)) / cw;
    uv = float2(0.5 + 0.5 * ndc.x, 0.5 - 0.5 * ndc.y);
    return !(any(uv < float2(0.0, 0.0)) || any(uv >= float2(1.0, 1.0)));
}

// source: own, manual 15 "Contact shadows"
float march_light(int2 origin_p, float3 pos, float3 n, float eye, float3 l, float max_dist, float jitter) {
    float ndl = dot(n, l);
    if (ndl <= 0.001) return 1.0;
    uint steps = min(uint(gParams.march.z), 64u);
    if (steps == 0u) return 1.0;
    float ds = depth_scale(eye);
    float ray_len = min(gParams.march.x * max(1.0, ds * 0.25), min(gParams.march.x * 4.0, max_dist));
    if (ray_len <= 1e-3) return 1.0;
    float texel_world = length(gParams.y_extent.xyz) * (orthographic() ? 1.0 : (eye * gParams.proj.x)) * gParams.source.w;
    float pixel_bias = texel_world * 1.25;
    float normal_bias = max(max(0.002, 0.0015 * ds), pixel_bias) * (1.0 + (1.0 - ndl));
    float3 origin = pos + n * normal_bias;
    float min_diff = max(max(0.0015, 0.001 * ds), pixel_bias * 0.75);
    float thickness = max(gParams.march.y + 0.004 * ds, min_diff * 3.0);
    float edge_margin = max(gParams.march.w, 1e-3);
    float2 origin_uv = (float2(origin_p) + 0.5) * gParams.source.zw;
    float2 origin_edge = min(origin_uv, float2(1.0, 1.0) - origin_uv);
    float origin_fade = smoothstep(0.0, edge_margin, min(origin_edge.x, origin_edge.y));
    if (origin_fade <= 1e-4) return 1.0;
    float occluded = 0.0;
    for (uint k = 0u; k < steps; ++k) {
        float f = (float(k) + jitter) / float(steps);
        float t = f * (0.4 + 0.6 * f);
        float3 sample_pos = origin + l * (t * ray_len);
        float2 uv;
        float ray_eye;
        if (!project_current(sample_pos, uv, ray_eye)) break;
        int2 sample_p = int2(uv * gParams.source.xy);
        if (all(sample_p == origin_p)) continue;
        float scene_eye = prepass_depth(sample_p);
        if (is_sky(scene_eye)) continue;
        float diff = ray_eye - scene_eye;
        if (diff > min_diff && diff < thickness) {
            float thin_w = 1.0 - smoothstep(thickness * 0.7, thickness, diff);
            float end_fade = 1.0 - smoothstep(0.7, 1.0, t);
            float2 edge = min(uv, float2(1.0, 1.0) - uv);
            float edge_fade = min(origin_fade, smoothstep(0.0, edge_margin, min(edge.x, edge.y)));
            occluded = max(occluded, thin_w * end_fade * edge_fade);
            if (occluded > 0.99) break;
        }
    }
    return 1.0 - occluded;
}

// Main directional light contact shadow (r) and normalised eye depth (g) for temporal reprojection and depth-safe lookup.
// source: own, manual 15 "Contact shadows"
[shader("fragment")]
float2 fsMarchMain(FullscreenOut i) : SV_Target {
    int2 p = int2(i.position.xy);
    float eye = prepass_depth(p);
    float packed_eye = eye * gParams.proj.y;
    if (is_sky(eye) || gParams.main_dir.w < 0.5) return float2(1.0, packed_eye);
    float3 n = prepass_normal(p);
    if (dot(n, n) < 0.25) return float2(1.0, packed_eye);
    n = normalize(n);
    float3 pos = view_position((float2(p) + 0.5) * gParams.source.zw, eye);
    float jitter = frac(gradient_noise(float2(p)) + gParams.temporal.w);
    float vis = march_light(p, pos, n, eye, gParams.main_dir.xyz, 1.0e20, jitter);
    return float2(vis, packed_eye);
}

// Up to four brightest local lights' contact shadows packed into rgba.
// source: own, manual 15 "Contact shadows"
[shader("fragment")]
float4 fsMarchLocal(FullscreenOut i) : SV_Target {
    int2 p = int2(i.position.xy);
    float eye = prepass_depth(p);
    if (is_sky(eye) || gParams.local_info.x == 0u) return float4(1.0, 1.0, 1.0, 1.0);
    float3 n = prepass_normal(p);
    if (dot(n, n) < 0.25) return float4(1.0, 1.0, 1.0, 1.0);
    n = normalize(n);
    float3 pos = view_position((float2(p) + 0.5) * gParams.source.zw, eye);
    uint count = min(gParams.local_info.x, 4u);
    float4 vis = float4(1.0, 1.0, 1.0, 1.0);
    // no continue in an unrolled loop (manual 07)
    [unroll] for (uint slot = 0u; slot < 4u; ++slot) {
        float4 lp = gParams.local_pos[slot];
        float3 to_light = lp.xyz - pos;
        float dist2 = dot(to_light, to_light);
        if (slot < count && dist2 > 1e-6 && dist2 < lp.w * lp.w) {
            float dist = sqrt(dist2);
            float3 l = to_light / dist;
            float4 ld = gParams.local_dir[slot];
            if (ld.w <= -1.5 || dot(-l, ld.xyz) >= ld.w) {
                float jitter = frac(gradient_noise(float2(p) + float2(float(slot + 1u) * 7.13, float(slot + 1u) * 3.71)) + gParams.temporal.w);
                vis[slot] = march_light(p, pos, n, eye, l, max(dist - 0.02, 0.0), jitter);
            }
        }
    }
    return vis;
}

// source: own, manual 15 "Contact shadows"
bool reproject_prev(int2 p, float eye, out int2 prev_pixel, out float prev_eye) {
    prev_pixel = int2(0, 0);
    prev_eye = 0.0;
    if (gParams.temporal.z < 0.5 || orthographic()) return false;
    if (gParams.temporal.z > 1.5) {
        prev_pixel = p;
        prev_eye = eye;
        return true;
    }
    float3 pos = view_position((float2(p) + 0.5) * gParams.source.zw, eye);
    float4 h = float4(pos, 1.0);
    float cw = dot(gParams.prev_row3, h);
    if (cw <= 1e-4) return false;
    float2 ndc = float2(dot(gParams.prev_row0, h), dot(gParams.prev_row1, h)) / cw;
    float2 uv = float2(0.5 + 0.5 * ndc.x, 0.5 - 0.5 * ndc.y);
    if (any(uv < float2(0.0, 0.0)) || any(uv >= float2(1.0, 1.0))) return false;
    prev_pixel = clamp(int2(uv * gParams.source.xy), int2(0, 0), source_size() - 1);
    prev_eye = cw;
    return true;
}

// The still run's sums count whole steps, so the same samples sum to the same bits in any order.
static const float kMainSteps = 4095.0;
static const float kLocalSteps = 127.0;
// source: own, manual 15 "Contact shadows"
float still_samples() { return gParams.temporal.z > 1.5 ? gParams.temporal.x : 1.0; }
// source: own, manual 15 "Contact shadows"
bool moving_frame() { return abs(gParams.temporal.z - 1.0) < 0.5; }
// A moving cycle's own blend starts on its first frame and becomes the history on its last, so no earlier frame stays in it.
// source: own, manual 15 "Contact shadows"
bool cycle_holds() { return gParams.still.z > 0.5; }
// source: own, manual 15 "Contact shadows"
bool cycle_ends() { return gParams.still.y > 14.5; }
// source: own, manual 15 "Contact shadows"
float cycle_weight() {
    float k = gParams.still.y;
    return k < 0.5 ? 1.0 : (cycle_holds() ? max(gParams.temporal.x, 1.0 / (k + 1.0)) : gParams.temporal.x);
}

// The main still sum, a whole number below 65536, as its high and low byte in an RG8Unorm texel.
// Two bytes of a sample sum (source: own, manual 15 "Contact shadows")
float2 pack_steps(float sum) {
    float hi = floor(sum / 256.0);
    return float2(hi, sum - hi * 256.0) / 255.0;
}
// Two bytes of a sample sum (source: own, manual 15 "Contact shadows")
float unpack_steps(float2 texel) { return round(texel.x * 255.0) * 256.0 + round(texel.y * 255.0); }
// source: own, manual 15 "Contact shadows"
float still_main(int2 at) { return unpack_steps(bindless_load(gPush.still, int3(at, 0)).rg); }

// The shown contact shadow, and the still run's sum of its samples that a still frame fades the shown one into.
struct TemporalMainOut {
    float2 shadow : SV_Target0;
    float2 still : SV_Target1;
};
// source: own, manual 15 "Contact shadows"
TemporalMainOut temporal_main_out(float2 shadow, float sum) {
    TemporalMainOut o;
    o.shadow = shadow;
    o.still = pack_steps(sum);
    return o;
}

// Temporal clamp for the main directional contact shadow (gPush.normals = raw, gPush.input = history, gPush.still = still sum).
// source: own, manual 15 "Contact shadows"
TemporalMainOut temporal_main(FullscreenOut i) {
    int2 p = int2(i.position.xy);
    int2 size = source_size();
    BindlessTexture2D raw_tex = bindless_texture_ref(gPush.normals);
    float2 c = raw_tex.Load(int3(p, 0)).rg;
    float eye = prepass_depth(p);
    if (is_sky(eye)) return temporal_main_out(c, 0.0);
    int2 prev_p;
    float cw;
    bool has_prev = gPush.normals != gPush.input && reproject_prev(p, eye, prev_p, cw);
    float2 old = has_prev ? bindless_load(gPush.input, int3(prev_p, 0)).rg : c;
    if (has_prev && abs(old.g * gParams.proj.w - cw) > gParams.temporal.y * cw) has_prev = false;
    if (has_prev && gParams.temporal.z > 2.5) return temporal_main_out(float2(old.r, c.g), still_main(prev_p));
    // Depth-guarded 3x3 tent filter on raw IGN-jittered visibility (never blurs history recursively or across depth edges).
    float filt = 0.0;
    float wsum = 0.0;
    float depth_tol = max(0.008, 0.02 * eye);
    float lo = c.r, hi = c.r;
    [unroll] for (int dy = -1; dy <= 1; ++dy) [unroll] for (int dx = -1; dx <= 1; ++dx) {
        int2 np = clamp(p + int2(dx, dy), int2(0, 0), size - 1);
        float2 nv = raw_tex.Load(int3(np, 0)).rg;
        lo = min(lo, nv.r);
        hi = max(hi, nv.r);
        if (abs(nv.g * gParams.proj.w - eye) <= depth_tol) {
            float w = (dx == 0 && dy == 0) ? 1.0 : ((dx == 0 || dy == 0) ? 0.5 : 0.25);
            filt += nv.r * w;
            wsum += w;
        }
    }
    float raw_vis = wsum > 0.0 ? (filt / wsum) : c.r;
    float steps = round(raw_vis * kMainSteps);
    if (!has_prev) return temporal_main_out(float2(raw_vis, c.g), moving_frame() ? round(raw_vis * 65535.0) : steps * still_samples());
    if (gParams.temporal.z > 1.5) {
        float count = gParams.temporal.x;
        float sum = (count > 1.5 ? still_main(prev_p) : 0.0) + steps;
        float mean = sum / (count * kMainSteps);
        float fade = gParams.still.x;
        float shown = fade >= 1.0 ? mean : lerp(old.r, mean, fade);
        return temporal_main_out(float2(shown, c.g), sum);
    }
    float prior = cycle_holds() ? still_main(prev_p) / 65535.0 : old.r;
    float cycle = round(saturate((gParams.still.y < 0.5 ? raw_vis : lerp(clamp(prior, lo - 0.02, hi + 0.02), raw_vis, cycle_weight()))) * 65535.0);
    if (cycle_ends()) return temporal_main_out(float2(cycle / 65535.0, c.g), cycle);
    if (old.r == raw_vis) return temporal_main_out(float2(raw_vis, c.g), cycle);
    float clamped = clamp(old.r, lo - 0.02, hi + 0.02);
    float moved = lerp(clamped, raw_vis, gParams.temporal.x);
    return temporal_main_out(float2(moved, c.g), cycle);
}

// source: own, manual 15 "Contact shadows"
[shader("fragment")]
TemporalMainOut fsTemporalMain(FullscreenOut i) { return temporal_main(i); }

// A camera that writes no history shows the same contact shadow and keeps no still sum.
// source: own, manual 15 "Contact shadows"
[shader("fragment")]
float2 fsTemporalMainShown(FullscreenOut i) : SV_Target { return temporal_main(i).shadow; }

struct TemporalLocalOut {
    float4 shadow : SV_Target0;
    float4 still : SV_Target1;
};
// source: own, manual 15 "Contact shadows"
TemporalLocalOut temporal_local_out(float4 shadow, float4 still) {
    TemporalLocalOut o;
    o.shadow = shadow;
    o.still = still;
    return o;
}

// Temporal clamp for local light contact shadows (gPush.normals = raw local, gPush.input = history local, gPush.history = history main for prev eye, gPush.still = still sum).
// source: own, manual 15 "Contact shadows"
TemporalLocalOut temporal_local(FullscreenOut i) {
    int2 p = int2(i.position.xy);
    int2 size = source_size();
    BindlessTexture2D raw_tex = bindless_texture_ref(gPush.normals);
    float4 c = raw_tex.Load(int3(p, 0));
    float eye = prepass_depth(p);
    if (is_sky(eye)) return temporal_local_out(c, c);
    int2 prev_p;
    float cw;
    bool has_prev = gPush.normals != gPush.input && reproject_prev(p, eye, prev_p, cw);
    if (has_prev) {
        float old_eye = bindless_load(gPush.history, int3(prev_p, 0)).g * gParams.proj.w;
        if (abs(old_eye - cw) > gParams.temporal.y * cw) has_prev = false;
    }
    float4 old = has_prev ? bindless_load(gPush.input, int3(prev_p, 0)) : c;
    if (has_prev && gParams.temporal.z > 2.5) return temporal_local_out(old, bindless_load(gPush.still, int3(prev_p, 0)));
    float4 filt = float4(0.0, 0.0, 0.0, 0.0);
    float wsum = 0.0;
    float depth_tol = max(0.008, 0.02 * eye);
    float4 lo = c, hi = c;
    [unroll] for (int dy = -1; dy <= 1; ++dy) [unroll] for (int dx = -1; dx <= 1; ++dx) {
        int2 np = clamp(p + int2(dx, dy), int2(0, 0), size - 1);
        float4 nv = raw_tex.Load(int3(np, 0));
        lo = min(lo, nv);
        hi = max(hi, nv);
        if (abs(prepass_depth(np) - eye) <= depth_tol) {
            float w = (dx == 0 && dy == 0) ? 1.0 : ((dx == 0 || dy == 0) ? 0.5 : 0.25);
            filt += nv * w;
            wsum += w;
        }
    }
    float4 raw_vis = wsum > 0.0 ? (filt / wsum) : c;
    float4 steps = round(raw_vis * kLocalSteps);
    if (!has_prev) return temporal_local_out(raw_vis, moving_frame() ? raw_vis : steps * still_samples());
    if (gParams.temporal.z > 1.5) {
        float count = gParams.temporal.x;
        float4 sum = (count > 1.5 ? bindless_load(gPush.still, int3(prev_p, 0)) : float4(0.0, 0.0, 0.0, 0.0)) + steps;
        float4 mean = sum / (count * kLocalSteps);
        float fade = gParams.still.x;
        float4 shown = fade >= 1.0 ? mean : lerp(old, mean, fade);
        return temporal_local_out(shown, sum);
    }
    float4 prior = cycle_holds() ? bindless_load(gPush.still, int3(prev_p, 0)) : old;
    float4 cycle = (gParams.still.y < 0.5 ? raw_vis : lerp(clamp(prior, lo - 0.02, hi + 0.02), raw_vis, cycle_weight()));
    if (cycle_ends()) return temporal_local_out(cycle, cycle);
    if (all(old == raw_vis)) return temporal_local_out(raw_vis, cycle);
    float4 clamped = clamp(old, lo - 0.02, hi + 0.02);
    float4 moved = lerp(clamped, raw_vis, gParams.temporal.x);
    return temporal_local_out(moved, cycle);
}

// source: own, manual 15 "Contact shadows"
[shader("fragment")]
TemporalLocalOut fsTemporalLocal(FullscreenOut i) { return temporal_local(i); }

// source: own, manual 15 "Contact shadows"
[shader("fragment")]
float4 fsTemporalLocalShown(FullscreenOut i) : SV_Target { return temporal_local(i).shadow; }
