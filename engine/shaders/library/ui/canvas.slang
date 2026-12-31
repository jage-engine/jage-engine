// UI canvas: fills, images, SDF text, rounded rectangles and borders, antialiased in the fragment stage.
import bindless;
import derivatives;
#include "bindless_ops.slang"

// flags: 1 the texture stores linear colour (encoded at sampling into the canvas's display encoding), 2 premultiplied alpha
// c0_rect holds clear in fsResolve; c0_*/c1_* hold up to two active rounded elliptical clips in fsMain
struct Push {
    float2 viewport;
    uint texture;
    uint sampler;
    uint flags;
    uint clip_count;
    uint behind;
    uint has_behind;
    float4 c0_rect;
    float4 c0_rx;
    float4 c0_ry;
    float4 c1_rect;
    float4 c1_rx;
    float4 c1_ry;
};  // 128 bytes
ConstantBuffer<Push> gPush;

// source: w3c2026
float3 srgb_to_linear(float3 c) {
    float3 curved = pow((max(c, 0.0) + 0.055) / 1.055, 2.4);
    return select(c > 0.04045, curved, c / 12.92);
}
// source: w3c2026
float3 linear_to_srgb(float3 c) {
    float3 curved = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return select(c > 0.0031308, curved, 12.92 * c);
}

struct VSOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    float4 color : COLOR0;
    float4 params : TEXCOORD1;
    nointerpolation uint mode : TEXCOORD2;
    nointerpolation float4 sides : TEXCOORD3;
    nointerpolation float4 radii : TEXCOORD4;
    float2 canvas_pos : TEXCOORD5;
};

// source: own, manual 13 "Canvas shaders"
[shader("vertex")]
VSOut vsMain(float2 position : POSITION, float2 uv : TEXCOORD0, float4 color : COLOR0, float4 params : TEXCOORD1, uint mode : TEXCOORD2, float4 sides : TEXCOORD3, float4 radii : TEXCOORD4) {
    VSOut o;
    // canvas pixels (top-left origin) to clip space
    float2 ndc = float2(position.x / gPush.viewport.x * 2.0 - 1.0, 1.0 - position.y / gPush.viewport.y * 2.0);
    o.position = float4(ndc, 0.0, 1.0);
    o.uv = uv;
    o.color = color;
    o.params = params;
    o.mode = mode;
    o.sides = sides;
    o.radii = radii;
    o.canvas_pos = position;
    return o;
}

// source: own, manual 13 "Corner radii"
float rounded_box(float2 p, float2 half_size, float radius) {
    float2 q = abs(p) - half_size + radius;
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - radius;
}

// Signed distance to a box with per-corner elliptical radii (x=TL, y=TR, z=BR, w=BL); corners are CSS-scaled so their zones never overlap.
// source: own, manual 13 "Corner radii"
float rounded_ellipse_box(float2 p, float2 half_size, float4 rx, float4 ry) {
    float2 a = abs(p) - half_size;
    float d = min(max(a.x, a.y), 0.0) + length(max(a, 0.0));
    float2 c0 = float2(-half_size.x + rx.x - p.x, -half_size.y + ry.x - p.y);
    if (rx.x > 0.0 && ry.x > 0.0 && c0.x > 0.0 && c0.y > 0.0) {
        float2 r = float2(rx.x, ry.x);
        if (r.x == r.y) return length(c0) - r.x;
        float k0 = length(c0 / r);
        return k0 * (k0 - 1.0) / length(c0 / (r * r));
    }
    float2 c1 = float2(p.x - (half_size.x - rx.y), -half_size.y + ry.y - p.y);
    if (rx.y > 0.0 && ry.y > 0.0 && c1.x > 0.0 && c1.y > 0.0) {
        float2 r = float2(rx.y, ry.y);
        if (r.x == r.y) return length(c1) - r.x;
        float k0 = length(c1 / r);
        return k0 * (k0 - 1.0) / length(c1 / (r * r));
    }
    float2 c2 = float2(p.x - (half_size.x - rx.z), p.y - (half_size.y - ry.z));
    if (rx.z > 0.0 && ry.z > 0.0 && c2.x > 0.0 && c2.y > 0.0) {
        float2 r = float2(rx.z, ry.z);
        if (r.x == r.y) return length(c2) - r.x;
        float k0 = length(c2 / r);
        return k0 * (k0 - 1.0) / length(c2 / (r * r));
    }
    float2 c3 = float2(-half_size.x + rx.w - p.x, p.y - (half_size.y - ry.w));
    if (rx.w > 0.0 && ry.w > 0.0 && c3.x > 0.0 && c3.y > 0.0) {
        float2 r = float2(rx.w, ry.w);
        if (r.x == r.y) return length(c3) - r.x;
        float k0 = length(c3 / r);
        return k0 * (k0 - 1.0) / length(c3 / (r * r));
    }
    return d;
}

// source: own, manual 13 "Corner radii"
float rounded_box_corners(float2 p, float2 half_size, float4 radii) {
    if (radii.x == radii.y && radii.y == radii.z && radii.z == radii.w) return rounded_box(p, half_size, radii.x);
    return rounded_ellipse_box(p, half_size, radii, radii);
}

// Abramowitz and Stegun 7.1.27 error function approximation (max error < 5e-4)
// source: abramowitz1964
float2 erf2(float2 x) {
    float2 s = sign(x), a = abs(x);
    float2 p = 1.0 + (((0.078108 * a + 0.000972) * a + 0.230389) * a + 0.278393) * a;
    p *= p;
    return s - s / (p * p);
}

// The blurred row at height `y` of a box whose corners (top-left, top-right, bottom-right, bottom-left) cut that row's two ends
// source: wallace-shadows, own, manual 13 "Box shadows"
float rounded_box_shadow_x(float x, float y, float sigma, float4 corners, float2 half_size) {
    float4 into = max(corners - (half_size.y + float4(y, y, -y, -y)), 0.0);
    float4 cut = corners - sqrt(max(corners * corners - into * into, 0.0));
    float2 ends = half_size.x - max(cut.xy, cut.wz);
    float2 integral = 0.5 + 0.5 * erf2((x + float2(-ends.y, ends.x)) * (0.70710678 / sigma));
    return integral.y - integral.x;
}

// After Evan Wallace, "Fast Rounded Rectangle Shadows" (CC0), with a radius per corner
// source: wallace-shadows, own, manual 13 "Box shadows"
float rounded_box_shadow(float2 p, float2 half_size, float sigma, float4 corners) {
    if (sigma <= 0.001) {
        float d = rounded_box_corners(p, half_size, corners);
        float aa = fine_width(d) * 0.7;
        return 1.0 - smoothstep(-aa, aa, d);
    }
    float low = p.y - half_size.y;
    float high = p.y + half_size.y;
    float start = clamp(-3.0 * sigma, low, high);
    float end = clamp(3.0 * sigma, low, high);
    float step = (end - start) / 8.0;
    float y = start + step * 0.5;
    float inv_two_var = 0.5 / (sigma * sigma);
    float norm = 0.39894228 / sigma;
    float value = 0.0;
    for (int k = 0; k < 8; ++k) {
        value += rounded_box_shadow_x(p.x, p.y - y, sigma, corners, half_size) * exp(-y * y * inv_two_var) * norm * step;
        y += step;
    }
    return saturate(value);
}

// The inside of a border with per-corner radii and per-side widths (top, right, bottom, left): elliptical inner corners
// source: own, manual 13 "Corner radii"
float inner_border_box(float2 p, float2 half_size, float4 radii, float4 sides) {
    float2 q = p - float2(sides.w - sides.y, sides.x - sides.z) * 0.5;
    float2 h = max(half_size - float2(sides.w + sides.y, sides.x + sides.z) * 0.5, 0.0);
    float4 rx = max(radii - float4(sides.w, sides.y, sides.y, sides.w), 0.0);
    float4 ry = max(radii - float4(sides.x, sides.x, sides.z, sides.z), 0.0);
    float pw = h.x * 2.0, ph = h.y * 2.0;
    float f = 1.0;
    if (rx.x + rx.y > pw && rx.x + rx.y > 0.0) f = min(f, pw / (rx.x + rx.y));
    if (rx.z + rx.w > pw && rx.z + rx.w > 0.0) f = min(f, pw / (rx.z + rx.w));
    if (ry.x + ry.w > ph && ry.x + ry.w > 0.0) f = min(f, ph / (ry.x + ry.w));
    if (ry.y + ry.z > ph && ry.y + ry.z > 0.0) f = min(f, ph / (ry.y + ry.z));
    return rounded_ellipse_box(q, h, rx * f, ry * f);
}

// Coverage of an elliptical rounded clip's four corners (hardware scissor already clips straight edges)
// source: own, manual 13 "Corner radii"
float rounded_clip_coverage(float2 p, float2 half_size, float4 rx, float4 ry) {
    float aa = max(fine_width(p.x), fine_width(p.y)) * 0.7;
    float2 c0 = float2(-half_size.x + rx.x - p.x, -half_size.y + ry.x - p.y);
    if (rx.x > 0.0 && ry.x > 0.0 && c0.x > 0.0 && c0.y > 0.0) {
        float2 r = float2(rx.x, ry.x);
        float d = r.x == r.y ? length(c0) - r.x : (length(c0 / r) * (length(c0 / r) - 1.0) / length(c0 / (r * r)));
        return 1.0 - smoothstep(-aa, aa, d);
    }
    float2 c1 = float2(p.x - (half_size.x - rx.y), -half_size.y + ry.y - p.y);
    if (rx.y > 0.0 && ry.y > 0.0 && c1.x > 0.0 && c1.y > 0.0) {
        float2 r = float2(rx.y, ry.y);
        float d = r.x == r.y ? length(c1) - r.x : (length(c1 / r) * (length(c1 / r) - 1.0) / length(c1 / (r * r)));
        return 1.0 - smoothstep(-aa, aa, d);
    }
    float2 c2 = float2(p.x - (half_size.x - rx.z), p.y - (half_size.y - ry.z));
    if (rx.z > 0.0 && ry.z > 0.0 && c2.x > 0.0 && c2.y > 0.0) {
        float2 r = float2(rx.z, ry.z);
        float d = r.x == r.y ? length(c2) - r.x : (length(c2 / r) * (length(c2 / r) - 1.0) / length(c2 / (r * r)));
        return 1.0 - smoothstep(-aa, aa, d);
    }
    float2 c3 = float2(-half_size.x + rx.w - p.x, p.y - (half_size.y - ry.w));
    if (rx.w > 0.0 && ry.w > 0.0 && c3.x > 0.0 && c3.y > 0.0) {
        float2 r = float2(rx.w, ry.w);
        float d = r.x == r.y ? length(c3) - r.x : (length(c3 / r) * (length(c3 / r) - 1.0) / length(c3 / (r * r)));
        return 1.0 - smoothstep(-aa, aa, d);
    }
    return 1.0;
}

// Sub-rect tiled sample with continuous derivatives and mip clamping inside the tile's pure-interior texels.
// source: own, manual 13 "Images"
float4 sample_tiled_image(float2 raw_uv, float2 raw_dx, float2 raw_dy, float4 sides) {
    bool rep_x = sides.z > 0.0;
    bool rep_y = sides.w > 0.0;
    float u0 = sides.x, v0 = sides.y;
    float u1 = abs(sides.z), v1 = abs(sides.w);
    float span_x = max(u1 - u0, 0.0);
    float span_y = max(v1 - v0, 0.0);
    float2 uv = float2(rep_x ? u0 + frac(raw_uv.x) * span_x : raw_uv.x,
                       rep_y ? v0 + frac(raw_uv.y) * span_y : raw_uv.y);
    uint tw_u = 1u, th_u = 1u;
    bindless_size(gPush.texture, tw_u, th_u);
    float2 tex_size = float2(float(max(tw_u, 1u)), float(max(th_u, 1u)));
    float2 uv_dx = float2(raw_dx.x * (rep_x ? span_x : 1.0), raw_dx.y * (rep_y ? span_y : 1.0));
    float2 uv_dy = float2(raw_dy.x * (rep_x ? span_x : 1.0), raw_dy.y * (rep_y ? span_y : 1.0));
    float2 tx_dx = uv_dx * tex_size;
    float2 tx_dy = uv_dy * tex_size;
    float lod = max(0.0, 0.5 * log2(max(max(dot(tx_dx, tx_dx), dot(tx_dy, tx_dy)), 1e-12)));
    float2 px0 = float2(u0, v0) * tex_size;
    float2 px1 = float2(u1, v1) * tex_size;
    bool span_px_x = px1.x > px0.x + 1e-3;
    bool span_px_y = px1.y > px0.y + 1e-3;
    int hi_mip = clamp(int(ceil(lod)), 0, 12);
    for (int k = 0; k < 12; ++k) {
        if (hi_mip <= 0) break;
        uint mw = max(1u, tw_u >> uint(hi_mip));
        uint mh = max(1u, th_u >> uint(hi_mip));
        float mip_scale = exp2(float(hi_mip));
        int x_min = int(ceil((px0.x - 1e-3) / mip_scale));
        int x_max = min(int(mw) - 1, int(floor((px1.x + 1e-3) / mip_scale)) - 1);
        int y_min = int(ceil((px0.y - 1e-3) / mip_scale));
        int y_max = min(int(mh) - 1, int(floor((px1.y + 1e-3) / mip_scale)) - 1);
        if ((!span_px_x || x_min <= x_max) && (!span_px_y || y_min <= y_max)) break;
        hi_mip -= 1;
    }
    uint mw = max(1u, tw_u >> uint(hi_mip));
    uint mh = max(1u, th_u >> uint(hi_mip));
    float mip_scale = exp2(float(hi_mip));
    int x_min = clamp(int(ceil((px0.x - 1e-3) / mip_scale)), 0, int(mw) - 1);
    int x_max = clamp(int(floor((px1.x + 1e-3) / mip_scale)) - 1, x_min, int(mw) - 1);
    int y_min = clamp(int(ceil((px0.y - 1e-3) / mip_scale)), 0, int(mh) - 1);
    int y_max = clamp(int(floor((px1.y + 1e-3) / mip_scale)) - 1, y_min, int(mh) - 1);
    float2 lo = (float2(float(x_min), float(y_min)) + 0.5) / float2(float(mw), float(mh));
    float2 hi = (float2(float(x_max), float(y_max)) + 0.5) / float2(float(mw), float(mh));
    return sample_bindless_level(gPush.texture, gPush.sampler, clamp(uv, lo, hi), min(lod, float(hi_mip)));
}

// source: own, manual 13 "Corner radii"
float clipped_alpha(float2 position, float alpha) {
    if (gPush.clip_count >= 1u) alpha *= rounded_clip_coverage(position - gPush.c0_rect.xy, gPush.c0_rect.zw, gPush.c0_rx, gPush.c0_ry);
    if (gPush.clip_count >= 2u) alpha *= rounded_clip_coverage(position - gPush.c1_rect.xy, gPush.c1_rect.zw, gPush.c1_rx, gPush.c1_ry);
    return alpha;
}

// source: own, manual 13 "Canvas shaders"
[shader("fragment")]
float4 fsMain(VSOut i) : SV_Target {
    float4 c = i.color;
    if (i.mode == 1) {
        float2 raw_dx = fine_ddx(i.uv), raw_dy = fine_ddy(i.uv);
        float4 t = (i.sides.z != 0.0 || i.sides.w != 0.0)
            ? sample_tiled_image(i.uv, raw_dx, raw_dy, i.sides)
            : sample_bindless(gPush.texture, gPush.sampler, i.uv);
        if ((gPush.flags & 2u) != 0u) t.rgb = t.a > 0.0 ? t.rgb / t.a : float3(0.0, 0.0, 0.0);
        if ((gPush.flags & 1u) != 0u) t.rgb = linear_to_srgb(t.rgb);
        c *= t;
        // params: the offset from a rounded box's centre and its half size, which cut the image to the box's corners
        float d = rounded_box_corners(i.params.xy, i.params.zw, i.radii);
        float aa = fine_width(d) * 0.7;
        if (i.params.z > 0.0 && i.params.w > 0.0) c.a *= 1.0 - smoothstep(-aa, aa, d);
    } else if (i.mode == 2) {
        // SDF text: the atlas stores (distance / radius) * 0.5 + 0.5; params.x = layout pixels per unit distance
        float d = sample_bindless(gPush.texture, gPush.sampler, i.uv).r;
        float dist = (d - 0.5) * 2.0 * i.params.x;  // signed distance in layout pixels, positive inside
        // sides.xy: distance units per texture coordinate; the ramp spans 1.5 target pixels at every scale, also on a stroke's centre line
        float2 du = fine_ddx(i.uv) * i.sides.xy, dv = fine_ddy(i.uv) * i.sides.xy;
        float width = max(sqrt((dot(du, du) + dot(dv, dv)) * 0.5) * i.params.x, 1e-5) * 0.75;
        float edge = dist + i.params.y;
        if (i.params.z > 0.5) {
            // Leave room for the ramp before the field saturates in the atlas padding.
            float rim = min(i.params.w, max(0.0, i.params.x - i.params.y - width));
            float outer = smoothstep(-width, width, edge + rim);
            if (i.params.z > 1.5) {
                float face = smoothstep(-width, width, edge);
                float4 ink = float4(c.rgb, 1.0) * (c.a * face) + i.radii * (outer - face);
                return ink * clipped_alpha(i.canvas_pos, 1.0);
            }
            c.a *= outer * 0.8;  // shadow
        } else c.a *= smoothstep(-width, width, edge);
    } else if (i.mode == 3 || i.mode == 4) {
        float d = rounded_box_corners(i.uv, float2(i.params.x, i.params.y), i.radii);
        float aa = fine_width(d) * 0.7;
        float coverage = 1.0 - smoothstep(-aa, aa, d);
        if (i.mode == 4) {
            float inner = i.params.w > 0.0 ? d + i.params.w : inner_border_box(i.uv, i.params.xy, i.radii, i.sides);
            coverage *= smoothstep(-aa, aa, inner);
        }
        c.a *= coverage;
    } else if (i.mode == 5) {
        bool is_inset = i.params.w < -0.5;
        float sigma = is_inset ? (-i.params.w - 1.0) : i.params.w;
        float2 elem_h = i.params.xy;
        float ed = rounded_box_corners(i.uv, elem_h, i.radii);
        float eaa = fine_width(ed) * 0.7;
        float2 sh_p = i.uv - i.sides.xy;
        float grow = is_inset ? -i.sides.z : i.sides.z;
        float2 sh_h = max(elem_h + grow, float2(0.0, 0.0));
        // the spread moves each round corner's radius along; a sharp corner stays sharp
        float4 sh_r = select(i.radii > 0.0, clamp(i.radii + grow, 0.0, 2.0 * min(sh_h.x, sh_h.y)), float4(0.0, 0.0, 0.0, 0.0));
        if (!is_inset) {
            float sh = (sh_h.x > 0.0 && sh_h.y > 0.0) ? rounded_box_shadow(sh_p, sh_h, sigma, sh_r) : 0.0;
            c.a *= sh * smoothstep(-eaa, eaa, ed);
        } else {
            float hole = (sh_h.x > 0.0 && sh_h.y > 0.0) ? rounded_box_shadow(sh_p, sh_h, sigma, sh_r) : 0.0;
            c.a *= (1.0 - hole) * (1.0 - smoothstep(-eaa, eaa, ed));
        }
    } else if (i.mode == 6 || i.mode == 7) {
        float t = i.mode == 6 ? (dot(i.uv, i.sides.xy) + i.sides.z) : (length((i.uv - i.sides.xy) * i.sides.zw) - i.params.z);
        if (i.params.w > 0.5) t = t - floor(t);
        float u = clamp(t, 0.0, 1.0) * (255.0 / 256.0) + (0.5 / 256.0);
        float4 g = sample_bindless(gPush.texture, gPush.sampler, float2(u, 0.5));
        c.rgb = g.rgb;
        c.a *= g.a;
        if (any(i.radii > 0.0)) {
            float d = rounded_box_corners(i.uv, i.params.xy, i.radii);
            float aa = fine_width(d) * 0.7;
            c.a *= 1.0 - smoothstep(-aa, aa, d);
        }
    }
    c.a = clipped_alpha(i.canvas_pos, c.a);
    return float4(c.rgb * c.a, c.a);  // premultiplied alpha output
}

// Into a linear target: the display-encoded panel over what is behind it in that encoding, as on the screen, decoded once, premultiplied
struct FullOut { float4 position : SV_Position; };

// source: own, manual 13 "Canvas shaders"
[shader("vertex")]
FullOut vsFull(uint id : SV_VertexID) {
    FullOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
    return o;
}

// source: own, manual 13 "Canvas shaders"
[shader("fragment")]
float4 fsResolve(FullOut i) : SV_Target {
    int3 at = int3(int2(i.position.xy), 0);
    float4 s = bindless_load(gPush.texture, at);
    float4 d = gPush.c0_rect;
    if (gPush.has_behind != 0) {
        float4 b = bindless_load(gPush.behind, at);
        if (s.a <= 0.0) return b;
        d = float4(b.a > 0.0 ? linear_to_srgb(b.rgb / b.a) : float3(0.0, 0.0, 0.0), b.a);
    }
    float a = s.a + d.a * (1.0 - s.a);
    if (a <= 0.0) return float4(0.0, 0.0, 0.0, 0.0);
    float3 encoded = (s.rgb + d.rgb * d.a * (1.0 - s.a)) / a;
    return float4(srgb_to_linear(encoded) * a, a);
}
