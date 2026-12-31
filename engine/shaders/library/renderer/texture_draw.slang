// Draw into a runtime or render texture on the render graph: clear, brush strokes and stamps with blend, mask and clip.
import bindless;
import post_common;

struct TextureDrawPush {
    float4 color;  // linear RGBA color or stamp tint
    float4 geom0;  // brush: start.xy, end.xy | stamp: center.xy, inv_size.xy
    float4 geom1;  // brush: r_start, r_end, p_start, p_end | stamp: uv_x, uv_y, uv_w, uv_h
    float4 geom2;  // target_w, target_h, cos_rot, sin_rot
    float4 params; // hardness, pad0, pad1, pad2
    uint4 tex;     // source_or_tip_index, source_sampler, mask_index, mask_sampler
    uint4 flags;   // op_kind (0 clear, 1 brush, 2 stamp), blend (0..6), mask_channel (0..4), tex_flags (bit 0 src premul)
};
ConstantBuffer<TextureDrawPush> gPush;

// source: own, manual 15 "Drawing into textures"
float eval_mask(float2 uv) {
    if (gPush.tex.z == 0u) return 1.0;
    float4 m = sample_level(gPush.tex.z, gPush.tex.w, uv, 0.0);
    uint ch = gPush.flags.z;
    if (ch == 1u) return saturate(m.r);
    if (ch == 2u) return saturate(luminance(m.rgb));
    if (ch == 3u) return saturate(1.0 - m.a);
    if (ch == 4u) return saturate(1.0 - m.r);
    return saturate(m.a);
}

// source: own, manual 15 "Drawing into textures"
void uneven_capsule(float2 p, float2 a, float2 b, float r0, float r1, out float sd, out float r_eff, out float t_eff, out float2 dvec) {
    float2 stroke = b - a;
    float span = length(stroke), drop = r0 - r1;
    bool at_end = r1 > r0;
    if (span > 1e-4 && abs(drop) < span) {
        float2 axis = stroke / span;
        float along = dot(p - a, axis);
        float across = abs(dot(p - a, float2(-axis.y, axis.x)));
        float tangent = sqrt((span - drop) * (span + drop));
        float centre = along - across * (drop / tangent);
        if (centre > 0.0 && centre < span) {
            t_eff = centre / span;
            r_eff = lerp(r0, r1, t_eff);
            dvec = p - (a + stroke * t_eff);
            sd = (drop * along + tangent * across) / span - r0;
            return;
        }
        at_end = centre >= span;
    }
    t_eff = at_end ? 1.0 : 0.0;
    r_eff = at_end ? r1 : r0;
    dvec = p - (at_end ? b : a);
    sd = length(dvec) - r_eff;
}

// What the blend state takes of a colour premultiplied by its coverage `a`: none for Erase, for Min the colour on white or, above 1, itself.
// source: own, manual 15 "Drawing into textures"
float4 blend_source(float3 rgb, float a) {
    if (gPush.flags.y == 2u) return float4(0.0, 0.0, 0.0, a);
    if (gPush.flags.y == 6u) return float4(max(rgb + (1.0 - a), rgb / a), a);
    return float4(rgb, a);
}

// source: own, manual 15 "Drawing into textures"
[shader("fragment")]
float4 fsTextureDraw(FullscreenOut i) : SV_Target0 {
    uint kind = gPush.flags.x;
    uint blend = gPush.flags.y;
    bool is_replace = (blend == 5u);
    bool is_min = (blend == 6u);
    float mask = eval_mask(i.uv);
    if (is_replace) {
        if (gPush.tex.z != 0u && mask <= 0.5) discard;
    } else {
        if (mask <= 0.0) discard;
    }

    if (kind == 0u) {
        float a = saturate(gPush.color.a * (is_replace ? 1.0 : mask));
        if (!is_replace && a <= 0.0) discard;
        return blend_source(gPush.color.rgb * a, a);
    }

    float2 px = i.uv * gPush.geom2.xy;

    if (kind == 1u) {
        float sd = 0.0, r_eff = 0.0, t_eff = 0.0;
        float2 dvec = float2(0.0, 0.0);
        float2 start = gPush.geom0.xy, end = gPush.geom0.zw;
        float2 radii = max(gPush.geom1.xy, 0.0);
        uneven_capsule(px, start, end, radii.x, radii.y, sd, r_eff, t_eff, dvec);
        // Paint on the flank follows the stroke axis, including pressure and the tip texture.
        if (radii.x != radii.y && t_eff > 0.0 && t_eff < 1.0) {
            float2 stroke = end - start;
            float span = length(stroke);
            t_eff = saturate(dot(px - start, stroke / span) / span);
            r_eff = lerp(radii.x, radii.y, t_eff);
            dvec = px - (start + stroke * t_eff);
        }
        if (r_eff <= 0.0) discard;
        float pressure = saturate(lerp(gPush.geom1.z, gPush.geom1.w, t_eff));
        float dist = sd + r_eff;
        float shape = 1.0;
        if (is_replace) {
            if (sd > 0.0) discard;
        } else {
            float hardness = saturate(gPush.params.x);
            float inner = r_eff * hardness;
            float edge0 = min(inner, max(r_eff - 1.0, 0.0));
            shape = 1.0 - smoothstep(edge0, r_eff, dist);
            if (shape <= 0.0) discard;
        }
        if (gPush.tex.x != 0u) {
            float c = gPush.geom2.z, s = gPush.geom2.w;
            float2 rot = float2(dvec.x * c + dvec.y * s, -dvec.x * s + dvec.y * c);
            float2 tip_uv = rot / (2.0 * max(r_eff, 1e-4)) + 0.5;
            if (tip_uv.x < 0.0 || tip_uv.x > 1.0 || tip_uv.y < 0.0 || tip_uv.y > 1.0) discard;
            float4 tip = sample_level(gPush.tex.x, gPush.tex.y, tip_uv, 0.0);
            if (is_replace) {
                if (tip.a <= 0.5) discard;
            } else {
                shape *= saturate(tip.a);
            }
        }
        float a = saturate(gPush.color.a * pressure * (is_replace ? 1.0 : (shape * mask)));
        if (!is_replace && a <= 0.0) discard;
        return blend_source(gPush.color.rgb * a, a);
    }

    // kind == 2u: stamp draw
    float2 rel = px - gPush.geom0.xy;
    float c = gPush.geom2.z, s = gPush.geom2.w;
    float2 local = float2(rel.x * c + rel.y * s, -rel.x * s + rel.y * c);
    float2 uv01 = local * gPush.geom0.zw + 0.5;
    if (uv01.x < 0.0 || uv01.x > 1.0 || uv01.y < 0.0 || uv01.y > 1.0) discard;
    float2 src_uv = gPush.geom1.xy + uv01 * gPush.geom1.zw;
    float4 texel = sample_level(gPush.tex.x, gPush.tex.y, src_uv, 0.0);
    bool src_premul = (gPush.flags.w & 1u) != 0u;
    float3 pm_rgb = src_premul ? texel.rgb : (texel.rgb * texel.a);
    float m_w = is_replace ? 1.0 : mask;
    float ca = max(gPush.color.a, 0.0);
    float out_a = saturate(texel.a * ca * m_w);
    float3 out_rgb = pm_rgb * gPush.color.rgb * (ca * m_w);
    if (!is_replace && out_a <= 0.0 && (is_min || max3(out_rgb) <= 0.0)) discard;
    return blend_source(out_rgb, out_a);
}
