// source: own, manual 16 "Loading screen in play"

// The loading screen blended over the splash frame; values come from jage::splash::loading_layout, CPU twin ReferenceCompositor.
import bindless;

struct LoadingPush {
    float2 screen; uint sampler; uint flags;          // flags: 1 image, 2 bar, 4 indicator, 8 status line
    float4 image_map;                                 // uv = pixel * xy + zw
    float4 bar;                                       // x0 y0 x1 y1 in pixels
    float4 indicator;                                 // centre x y, radius, half width
    float4 text_rect;                                 // x0 y0 x1 y1 in pixels
    float4 color;                                     // rgb, visibility in w
    float4 params;                                    // progress, the indicator's head as cos and sin, the track's alpha
    uint image_texture; uint text_texture; float bar_alpha; float text_alpha;
};  // 128 bytes
ConstantBuffer<LoadingPush> gPush;

struct VSOut { float4 position : SV_Position; };

[shader("vertex")]
VSOut vsMain(uint id : SV_VertexID) {
    VSOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
    o.position.y = -o.position.y;
    return o;
}

// coverage of a bar with round ends, one pixel of edge
float bar_coverage(float2 p, float4 r) {
    float2 c = 0.5 * (r.xy + r.zw);
    float2 h = 0.5 * (r.zw - r.xy);
    float2 d = abs(p - c) - float2(h.x - h.y, 0.0);
    float sd = length(max(d, 0.0)) + min(max(d.x, d.y), 0.0) - h.y;
    return saturate(0.5 - sd);
}

[shader("fragment")]
float4 fsLoading(VSOut i) : SV_Target {
    float2 p = i.position.xy;
    float visible = gPush.color.w;
    float3 image = float3(0.0, 0.0, 0.0);
    float image_alpha = 0.0;
    if ((gPush.flags & 1u) != 0u) {
        float4 t = sample_bindless_level(gPush.image_texture, gPush.sampler, p * gPush.image_map.xy + gPush.image_map.zw, 0.0);  // premultiplied
        image = t.rgb * visible;
        image_alpha = t.a * visible;
    }
    float part = 0.0;
    if ((gPush.flags & 2u) != 0u) {
        float track = bar_coverage(p, gPush.bar);
        float filled = gPush.bar.x + (gPush.bar.z - gPush.bar.x) * gPush.params.x;
        part = max(part, track * gPush.bar_alpha * max(gPush.params.w, saturate(filled - p.x + 0.5)));
    }
    if ((gPush.flags & 4u) != 0u) {
        float2 d = p - gPush.indicator.xy;
        float r = length(d);
        float ring = saturate(0.5 + gPush.indicator.w - abs(r - gPush.indicator.z));
        float head = r > 0.0 ? 0.5 + 0.5 * dot(d, gPush.params.yz) / r : 0.0;
        part = max(part, ring * (gPush.params.w + (1.0 - gPush.params.w) * head * head));
    }
    if ((gPush.flags & 8u) != 0u && p.x >= gPush.text_rect.x && p.x < gPush.text_rect.z && p.y >= gPush.text_rect.y && p.y < gPush.text_rect.w) {
        float2 uv = (p - gPush.text_rect.xy) / (gPush.text_rect.zw - gPush.text_rect.xy);
        part = max(part, sample_bindless_level(gPush.text_texture, gPush.sampler, uv, 0.0).a * gPush.text_alpha);
    }
    part *= visible;
    float under = image_alpha * (1.0 - part);
    return float4(gPush.color.rgb * part + image * (1.0 - part), part + under);
}
