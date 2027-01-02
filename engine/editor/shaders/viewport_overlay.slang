// source: own, manual 14 "Viewport"

// The Scene view's overlay lines and dots in a layer of their own, tested against the frame's view depth: the hidden part draws faint.
// The layer keeps the strongest of what overlaps, so a bundle of faint lines stays faint; fsLayer puts it over the display image.
import bindless;
import post_common;

struct Overlay { float4 a; float4 b; float4 color; };   // a, b: pixel x and y, view depth, half width; b.w: the hidden part's opacity
StructuredBuffer<Overlay> gOverlay;

// depth: the layer in fsLayer; ground: the frame's linear depth, at ground_scale of the view's pixels; has: 1 the id pass's depth, 2 the ground
struct OverlayPush { float2 size; uint depth; uint ground; float2 ground_scale; uint has; uint water; };
ConstantBuffer<OverlayPush> gPush;

struct OverlayVaryings {
    float4 position : SV_Position;
    nointerpolation uint index : TEXCOORD0;
};

float nearest(int3 px) {
    float drawn = (gPush.has & 1u) != 0u ? bindless_texture(gPush.depth).Load(px).r : 0.0;
    float ground = (gPush.has & 2u) != 0u ? bindless_texture(gPush.ground).Load(int3(int2(float2(px.xy) * gPush.ground_scale), 0)).r : drawn;
    return drawn > 0.0 ? (ground > 0.0 ? min(drawn, ground) : drawn) : ground;
}

[shader("vertex")]
OverlayVaryings vsOverlay(uint id : SV_VertexID) {
    static const float2 kCorner[6] = {float2(-1, -1), float2(1, -1), float2(1, 1), float2(-1, -1), float2(1, 1), float2(-1, 1)};
    Overlay o = gOverlay[id / 6];
    float2 c = kCorner[id % 6];
    float2 along = o.b.xy - o.a.xy;
    float len = length(along);
    along = len > 1e-3 ? along / len : float2(1, 0);
    float reach = o.a.w + 1.0;
    float2 p = (c.x < 0 ? o.a.xy : o.b.xy) + along * c.x * reach + float2(-along.y, along.x) * c.y * reach;
    OverlayVaryings v;
    v.position = float4(p.x / gPush.size.x * 2.0 - 1.0, 1.0 - p.y / gPush.size.y * 2.0, 0.5, 1.0);
    v.index = id / 6;
    return v;
}

[shader("fragment")]
float4 fsOverlay(OverlayVaryings v) : SV_Target0 {
    Overlay o = gOverlay[v.index];
    float2 p = v.position.xy, ab = o.b.xy - o.a.xy;
    float t = saturate(dot(p - o.a.xy, ab) / max(dot(ab, ab), 1e-6));
    float cover = saturate(o.a.w + 0.5 - distance(p, o.a.xy + ab * t));
    if (cover <= 0.0) discard;
    float depth = o.a.z < 0.0 ? lerp(-o.a.z, -o.b.z, t) : 1.0 / lerp(1.0 / o.a.z, 1.0 / o.b.z, t);
    int3 px = int3(int2(p), 0);
    float drawn = nearest(px);
    // a hundredth of the distance keeps a line on a surface in view
    bool hidden = drawn > 0.0 && depth > drawn * 1.01 + 0.05;
    float alpha = o.color.a * cover * (hidden ? o.b.w : 1.0);
    return float4(o.color.rgb * alpha, alpha);
}

[shader("fragment")]
float4 fsLayer(FullscreenOut i) : SV_Target0 { return bindless_texture(gPush.depth).Load(int3(int2(i.position.xy), 0)); }

// size: the pixels of the map a pixel of this target stands for
[shader("fragment")]
float4 fsDrawn(FullscreenOut i) : SV_Target0 { return float4(bindless_texture(gPush.depth).Load(int3(int2(floor(i.position.xy) * gPush.size), 0)).r, 0.0, 0.0, 1.0); }

[shader("fragment")]
float4 fsCover(FullscreenOut i) : SV_Target0 {
    float depth = nearest(int3(int2(i.position.xy), 0));
    if ((gPush.has & 4u) != 0u) {
        float water = abs(bindless_texture(gPush.water).Load(int3(int2(i.position.xy * gPush.ground_scale), 0)).r);
        if (water > 0.0 && water < 1e29 && (depth <= 0.0 || water < depth)) depth = -water;
    }
    return float4(depth, 0.0, 0.0, 1.0);
}
