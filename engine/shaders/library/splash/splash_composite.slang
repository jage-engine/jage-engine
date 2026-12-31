// The splash frame in one full-screen pass; values come from jage::splash::evaluate, CPU twin ReferenceCompositor.
import bindless;

struct CompositePush {
    float2 screen; uint sampler; uint flags;          // flags: 1 background image, 2 logo, 4 engine, 8 scene, 16 scene is linear, 32 DarkOnLight, 64 strip
    float4 background;                                // rgb, overlay opacity in w
    float4 background_map;                            // uv = pixel * xy + zw
    float4 logo_rect;                                 // x0 y0 x1 y1 in pixels
    float4 engine_rect;
    uint background_texture; uint logo_texture; uint engine_texture; uint scene_texture;
    float4 weights;                                   // logo alpha, engine alpha, scene weight, the strip's way right in logo widths
    uint strip_texture; float strip_scale; float strip_offset; float strip_edge;  // where the strip's picture lies on the logo
};  // 128 bytes
ConstantBuffer<CompositePush> gPush;

struct VSOut { float4 position : SV_Position; };

// source: own, manual 16 "Drawing"
[shader("vertex")]
VSOut vsMain(uint id : SV_VertexID) {
    VSOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
    o.position.y = -o.position.y;
    return o;
}

// source: own, manual 16 "Drawing"
float3 overlay(float3 c) {
    float ov = gPush.background.w;
    if ((gPush.flags & 32u) == 0u) {
        float m = max(c.r, max(c.g, c.b));
        float s = m > 0.0 ? min(1.0, 0.5 / m) : 1.0;
        return c * (1.0 - ov) + c * s * ov;
    }
    float n = min(c.r, min(c.g, c.b));
    float k = n < 0.5 ? (0.5 - n) / (1.0 - n) : 0.0;
    return c + (1.0 - c) * ov * k;
}

// source: own, manual 16 "Drawing"
float3 draw_logo(float3 c, float2 p, float4 rect, uint texture, float alpha, bool moves) {
    if (p.x < rect.x || p.x >= rect.z || p.y < rect.y || p.y >= rect.w || alpha <= 0.0) return c;
    float2 uv = (p - rect.xy) / (rect.zw - rect.xy);
    float row = uv.y * gPush.strip_scale + gPush.strip_offset;
    float4 t;  // premultiplied
    if (moves && row >= gPush.strip_edge && row < 0.5 - gPush.strip_edge) {
        float4 moved = sample_bindless_level(gPush.strip_texture, gPush.sampler, float2(uv.x - gPush.weights.w, row + 0.5), 0.0);
        t = moved + sample_bindless_level(gPush.strip_texture, gPush.sampler, float2(uv.x, row), 0.0) * (1.0 - moved.a);
    } else {
        t = sample_bindless_level(texture, gPush.sampler, uv, 0.0);
    }
    return c * (1.0 - t.a * alpha) + t.rgb * alpha;
}

// source: w3c2026
float3 to_srgb(float3 c) { float3 lo = c * 12.92; float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055; return select(c <= 0.0031308, lo, hi); }

// source: own, manual 16 "Drawing"
[shader("fragment")]
float4 fsComposite(VSOut i) : SV_Target {
    float2 p = i.position.xy;
    float3 c = gPush.background.rgb;
    if ((gPush.flags & 1u) != 0u) {
        float4 b = sample_bindless_level(gPush.background_texture, gPush.sampler, p * gPush.background_map.xy + gPush.background_map.zw, 0.0);
        c = b.rgb + c * (1.0 - b.a);  // premultiplied
    }
    c = overlay(c);
    if ((gPush.flags & 2u) != 0u) c = draw_logo(c, p, gPush.logo_rect, gPush.logo_texture, gPush.weights.x, false);
    if ((gPush.flags & 4u) != 0u) c = draw_logo(c, p, gPush.engine_rect, gPush.engine_texture, gPush.weights.y, (gPush.flags & 64u) != 0u);
    float3 q = round(saturate(c) * 255.0) / 255.0;
    float3 s = float3(0.0, 0.0, 0.0);  // no scene texture: the splash fades to black
    if ((gPush.flags & 8u) != 0u) {
        s = sample_bindless_level(gPush.scene_texture, gPush.sampler, p / gPush.screen, 0.0).rgb;
        if ((gPush.flags & 16u) != 0u) s = to_srgb(saturate(s));
    }
    q = lerp(q, s, gPush.weights.z);
    return float4(q, 1.0);
}
