// Screen-space Burley subsurface scattering pass and debug view 29 (manual 15, "Skin shading").
import bindless;
import post_common;
#include "bindless_ops.slang"

struct SkinScatterParams {
    float4 taps[128];       // 8 slots x 16 taps: xyz = normalized table weight, w = radius_m
    float4 profile_d[8];    // 8 slots: xyz = d in metres, w = asfloat(delta_mask)
    float4 proj_scale;      // x = proj[0][0], y = proj[1][1], z = proj[0][2], w = proj[1][2]
    float4 proj_ortho;      // x = proj[0][3], y = proj[1][3], z = ortho (0/1), w = near
    float4 viewport;        // x = width, y = height, z = 1/width, w = 1/height
};
ConstantBuffer<SkinScatterParams> gParams;

struct SkinScatterPush {
    uint skin_diffuse;
    uint skin_coverage;
    uint prepass_depth;
    uint prepass_normals;
    uint tap_count;
    uint jitter_phase;
    uint pad0;
    uint pad1;
};
ConstantBuffer<SkinScatterPush> gPush;

// source: own, manual 15 "Skin shading"
[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

// source: own, manual 15 "Skin shading"
float3 view_pos_at(int2 p, float eye) {
    float2 uv = (float2(p) + 0.5) * gParams.viewport.zw;
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    if (gParams.proj_ortho.z > 0.5) {
        float vx = (ndc.x - gParams.proj_ortho.x) / gParams.proj_scale.x;
        float vy = (ndc.y - gParams.proj_ortho.y) / gParams.proj_scale.y;
        return float3(vx, vy, -eye);
    }
    float vx = ((ndc.x + gParams.proj_scale.z) / gParams.proj_scale.x) * eye;
    float vy = ((ndc.y + gParams.proj_scale.w) / gParams.proj_scale.y) * eye;
    return float3(vx, vy, -eye);
}

// source: burley2015, own, manual 15 "Skin shading"
float burley_ratio(float r_3d, float r_k, float dc) {
    float num = exp(-r_3d / dc) + exp(-r_3d / (3.0 * dc));
    float den = exp(-r_k / dc) + exp(-r_k / (3.0 * dc));
    return den > 0.0 ? saturate((num / den) * (r_k / r_3d)) : 0.0;
}

// source: jimenez2014
float gradient_noise(float2 pixel) {
    return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))));
}

// source: own, manual 15 "Skin shading"
bool resolve_skin_slot(int2 pix, int2 size, out uint slot, out float eye_c) {
    float alpha = bindless_load(gPush.prepass_normals, int3(pix, 0)).a;
    eye_c = bindless_load(gPush.prepass_depth, int3(pix, 0)).r;
    if (alpha >= 1.5) {
        slot = min(uint(round(alpha)) - 2u, 7u);
        return true;
    }
    // MSAA edge pixel whose centre missed skin in the 1-sample prepass: pick nearest skin cardinal neighbour.
    int2 offs[4] = {int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};
    float best_eye = 1e30;
    uint best_slot = 0u;
    bool found = false;
    for (uint n = 0u; n < 4u; ++n) {
        int2 q = clamp(pix + offs[n], int2(0, 0), size - 1);
        float qa = bindless_load(gPush.prepass_normals, int3(q, 0)).a;
        if (qa < 1.5) continue;
        float qe = bindless_load(gPush.prepass_depth, int3(q, 0)).r;
        if (!found || qe < best_eye) {
            best_eye = qe;
            best_slot = min(uint(round(qa)) - 2u, 7u);
            found = true;
        }
    }
    slot = best_slot;
    eye_c = best_eye;
    return found;
}

// source: burley2015, jimenez2014, own, manual 15 "Skin shading"
[shader("fragment")]
float4 fsMain(FullscreenOut i) : SV_Target0 {
    int2 size = int2(gParams.viewport.xy);
    int2 pix = clamp(int2(i.position.xy), int2(0, 0), size - 1);
    float4 ac = bindless_load(gPush.skin_coverage, int3(pix, 0));
    float a_c = ac.a;
    if (a_c <= 0.0) discard;
    float3 s_alb = saturate(ac.rgb / a_c);
    float3 alb_c = s_alb * s_alb;
    float3 diff_c = bindless_load(gPush.skin_diffuse, int3(pix, 0)).rgb;

    uint slot;
    float eye_c;
    if (!resolve_skin_slot(pix, size, slot, eye_c)) return float4(diff_c * alb_c, 0.0);

    float4 pd = gParams.profile_d[slot];
    float3 d = pd.xyz;
    uint delta_mask = asuint(pd.w);
    uint taps = min(gPush.tap_count, 16u);
    if (taps == 0u || !(max(d.x, max(d.y, d.z)) > 0.0)) return float4(diff_c * alb_c, 0.0);

    float depth_div = gParams.proj_ortho.z > 0.5 ? 1.0 : max(eye_c, max(gParams.proj_ortho.w, 1e-4));
    float2 px_per_m = float2(0.5 * gParams.viewport.x * abs(gParams.proj_scale.x), 0.5 * gParams.viewport.y * abs(gParams.proj_scale.y)) / depth_div;
    uint slot_base = slot * 16u;
    float r_max = gParams.taps[slot_base + (taps - 1u)].w;
    if (r_max * max(px_per_m.x, px_per_m.y) < 0.5) return float4(diff_c * alb_c, 0.0);

    float3 p_c = view_pos_at(pix, eye_c);
    float ign = gradient_noise(float2(pix));
    float phase_off = gPush.jitter_phase != 0u ? frac(float(gPush.jitter_phase) * 0.61803398875) : 0.0;
    float base_angle = 6.28318530718 * frac(ign + phase_off);

    // Tap 0 holds the analytical Burley centre-disk mass at r = 0 (zero extra texture fetch).
    float3 w0 = gParams.taps[slot_base].xyz;
    float3 num = w0 * diff_c;
    float3 den = w0 * a_c;
    for (uint k = 1u; k < taps; ++k) {
        float4 tap = gParams.taps[slot_base + k];
        float r_k = tap.w;
        float angle = float(k - 1u) * 2.39996322973 + base_angle;
        int2 q = int2(round(float2(pix) + float2(cos(angle), sin(angle)) * (r_k * px_per_m)));
        if (q.x < 0 || q.y < 0 || q.x >= size.x || q.y >= size.y) continue;
        float cov_i = bindless_load(gPush.skin_coverage, int3(q, 0)).a;
        if (cov_i <= 0.0) continue;
        float3 diff_i = bindless_load(gPush.skin_diffuse, int3(q, 0)).rgb;
        float eye_i = bindless_load(gPush.prepass_depth, int3(q, 0)).r;
        float3 p_i = view_pos_at(q, eye_i);
        float r_3d = max(length(p_i - p_c), r_k);
        float3 w = float3(0.0, 0.0, 0.0);
        if ((delta_mask & 1u) == 0u && d.x > 0.0) w.x = tap.x * burley_ratio(r_3d, r_k, d.x);
        if ((delta_mask & 2u) == 0u && d.y > 0.0) w.y = tap.y * burley_ratio(r_3d, r_k, d.y);
        if ((delta_mask & 4u) == 0u && d.z > 0.0) w.z = tap.z * burley_ratio(r_3d, r_k, d.z);
        num += w * diff_i;
        den += w * cov_i;
    }

    float3 out_irr;
    out_irr.x = ((delta_mask & 1u) != 0u || !(den.x > 1e-6)) ? diff_c.x : (a_c * (num.x / den.x));
    out_irr.y = ((delta_mask & 2u) != 0u || !(den.y > 1e-6)) ? diff_c.y : (a_c * (num.y / den.y));
    out_irr.z = ((delta_mask & 4u) != 0u || !(den.z > 1e-6)) ? diff_c.z : (a_c * (num.z / den.z));
    return float4(out_irr * alb_c, 0.0);
}

// Debug view 29: split diffuse with a diagonal slot-colour stripe per profile slot (0..7).
// source: own, manual 15 "Skin shading"
[shader("fragment")]
float4 fsDebug(FullscreenOut i) : SV_Target0 {
    int2 size = int2(gParams.viewport.xy);
    int2 pix = clamp(int2(i.position.xy), int2(0, 0), size - 1);
    float4 ac = bindless_load(gPush.skin_coverage, int3(pix, 0));
    float a_c = ac.a;
    if (a_c <= 0.0) return float4(0.05, 0.05, 0.05, 1.0);
    float3 s_alb = saturate(ac.rgb / a_c);
    float3 diff_c = (bindless_load(gPush.skin_diffuse, int3(pix, 0)).rgb / max(a_c, 1e-4)) * (s_alb * s_alb);
    uint slot = 0u;
    float eye_c = 0.0;
    bool ok = resolve_skin_slot(pix, size, slot, eye_c);
    float3 palette[8] = {
        float3(0.95, 0.30, 0.25), float3(0.95, 0.70, 0.20), float3(0.30, 0.85, 0.35), float3(0.20, 0.75, 0.95),
        float3(0.45, 0.45, 1.00), float3(0.90, 0.35, 0.90), float3(0.95, 0.95, 0.95), float3(0.60, 0.90, 0.75)
    };
    float3 col = diff_c;
    if (ok && fmod(floor(float(pix.x + pix.y) / 6.0), 4.0) < 1.0) col = lerp(col, palette[slot], 0.35);
    return float4(col, 1.0);
}
