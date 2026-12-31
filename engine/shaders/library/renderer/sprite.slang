// Sprites (manual 46): a quad per instance-store record whose inverse transpose holds sixteen raw sprite words.
// the texture slots profile's split (manual 07, "Texture slots"): a draw reads its page as a 2D texture or an array
#define JAGE_SLOTS_2D 9
#define JAGE_SLOTS_ARRAY 4
#define JAGE_SLOTS_CUBE 1
import bindless;
import bindless_array;
import common;
import sprite_grid;
#include "instance_id.slang"
#include "records_ops.slang"

// lit.slang's push block
struct DrawPush { uint instance_base; uint ssao; uint ssao_sampler; uint pad1; uint material; uint depth; uint opaque; uint scene_sampler; };
ConstantBuffer<DrawPush> gPush;

// GpuInstance::flags: the record holds sprite words in place of its inverse transpose
public static const uint kInstanceSprite = 0x08u;
// Material::features: the page is a 2D array texture, the layer in word 3
public static const uint kFeatureSpriteArray = 1u << 11;

// The record's words 16 to 31, read raw: a sprite record has no inverse transpose and no float in these words.
// source: own, manual 46 "Sprite words"
public uint[16] sprite_words(uint entry) {
    uint base = (instance_pair(entry * 8u).x & kVisibleIndex) * 16u + 64u;
    uint w[16];
    for (uint q = 0u; q < 4u; ++q) {
        uint4 v = instance_words(base + q * 16u);
        w[q * 4u] = v.x; w[q * 4u + 1u] = v.y; w[q * 4u + 2u] = v.z; w[q * 4u + 3u] = v.w;
    }
    return w;
}

// Unsigned normalized 16-bit value (source: own, manual 46 "Drawing sprites")
float unorm16(uint v) { return float(v & 0xFFFFu) / 65535.0; }

public struct SpriteVertex {
    public float4 clip;
    public float4 previous_clip;
    public float2 uv;           // page uv of the corner (texels over the page size, origin top-left); Tiled: unwrapped past the centre
    public float layer;         // array layer; 0 on a 2D page
    public uint layers;
    public uint page_flags;     // the record's flags
    public float2 local;        // 0 to 1 over the drawn quad (Sliced and Tiled: the grid's inner lines at the borders' shares)
    public float4 color;        // linear
    public float3 world_position;
    public float3x3 world_axes; // a row per world axis, the x axis negated by a flip: the tangent frame
    public uint rank;           // the sorting layer's rank, word 3 bits 24 to 31
    public float4 rect;         // the sprite's rect in page uv: x, y, width, height
    public float2 page_size;    // texels
    public uint mode;           // draw mode: 0 Simple, 1 Sliced, 2 Tiled (word 3 bits 16 to 17)
    public float2 cell;         // texels from the rect's bottom-left corner; Tiled: unwrapped, the centre repeated `tiles` times
    public float4 border;       // texels: left, bottom, right, top
    public float2 tiles;        // Tiled: the centre's repeats along x and y (words 10 and 11); 1 otherwise
    public float2 rect_texels;  // the rect's width and height in texels, exact (word 1)
};

// A corner of the quad: `grid_uv` is the mesh's position in the unit quad, the record's world places it.
// source: own, manual 46 "Drawing sprites"
public SpriteVertex sprite_vertex(uint entry, float2 grid_uv) {
    Instance inst = instance_at(entry);
    uint w[16] = sprite_words(entry);
    SpriteVertex o;
    o.mode = (w[3] >> 16u) & 3u;
    o.border = float4(float(w[6] & 0xFFFFu), float(w[6] >> 16u), float(w[7] & 0xFFFFu), float(w[7] >> 16u));
    o.tiles = o.mode == 2u ? float2(float(w[10]), float(w[11])) / 65536.0 : float2(1.0, 1.0);
    float2 rect_size = float2(float(w[1] & 0xFFFFu), float(w[1] >> 16u));
    o.rect_texels = rect_size;
    float2 local = grid_uv;
    o.cell = grid_uv * rect_size;
    if (o.mode != 0u) {
        // Sliced and Tiled: the grid's inner lines move to the borders' shares of the drawn size (words 8 and 9)
        uint2 line = uint2(round(clamp(grid_uv, 0.0, 1.0) * 3.0));
        float2 x = sprite_grid_line(line.x, unorm16(w[8]), unorm16(w[9]), o.border.x, o.border.z, rect_size.x, o.tiles.x);
        float2 y = sprite_grid_line(line.y, unorm16(w[8] >> 16u), unorm16(w[9] >> 16u), o.border.y, o.border.w, rect_size.y, o.tiles.y);
        local = float2(x.x, y.x);
        o.cell = float2(x.y, y.y);
    }
    float4 corner = float4(local, 0.0, 1.0);
    float4 world = mul(inst.world, corner);
    o.previous_clip = mul(gCamera.prev_view_projection, mul(inst.prev_world, corner));
    o.clip = mul(gCamera.view_projection, world);
    o.world_position = world.xyz;
    float2 page = float2(float(w[2] & 0xFFFFu), float(w[2] >> 16u));
    float2 at = float2(float(w[0] & 0xFFFFu), float(w[0] >> 16u));
    float2 size = float2(float(w[1] & 0xFFFFu), float(w[1] >> 16u));
    o.page_size = page;
    o.rect = float4(at / page, size / page);
    o.uv = (at + float2(o.cell.x, size.y - o.cell.y)) / page;
    o.layer = float(w[3] & 0xFFFFu);
    o.layers = inst.layers;
    o.page_flags = inst.flags;
    o.local = local;
    o.color = float4(unorm16(w[4]), unorm16(w[4] >> 16u), unorm16(w[5]), unorm16(w[5] >> 16u));
    float3x3 axes = transpose(float3x3(inst.world[0].xyz, inst.world[1].xyz, inst.world[2].xyz));  // a row per axis of the world matrix
    o.world_axes = (inst.flags & kInstanceNegativeDet) != 0u ? float3x3(-axes[0], axes[1], axes[2]) : axes;
    o.rank = w[3] >> 24u;
    return o;
}

struct SpriteVOut {
    float4 clip_now : TEXCOORD11;
    float4 clip_prev : TEXCOORD12;
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation float4 rect : TEXCOORD1;
    nointerpolation float3 page : TEXCOORD2;  // width, height, layer
    float4 color : COLOR0;
    float2 plane_position : TEXCOORD8;
    nointerpolation float4 plane_axes : TEXCOORD9;
    nointerpolation uint plane_layers : TEXCOORD10;
    float view_depth : TEXCOORD3;
    float2 cell : TEXCOORD4;                    // texels from the rect's bottom-left, unwrapped for Tiled
    nointerpolation float4 border : TEXCOORD5;  // texels: left, bottom, right, top
    nointerpolation float3 tiling : TEXCOORD6;  // Tiled's repeats in x and y, the draw mode
    nointerpolation float2 rect_texels : TEXCOORD7;  // the rect's size in texels, exact
};

struct SpriteOut {
    float4 color : SV_Target0;
#ifdef JAGE_FORWARD_MOTION
    float4 velocity : SV_Target1;
    float depth : SV_Target2;
#elif defined(JAGE_FORWARD_DEPTH)
    float depth : SV_Target1;
#endif
};

// source: own, manual 46 "Drawing sprites"
[shader("vertex")]
SpriteVOut vsSprite(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, uint instance_id : SV_JageInstance) {
    SpriteVertex v = sprite_vertex(gPush.instance_base + instance_id, position.xy);
    SpriteVOut o;
    o.position = v.clip;
    o.clip_now = v.clip;
    o.clip_prev = v.previous_clip;
    o.uv = v.uv;
    o.rect = v.rect;
    o.page = float3(v.page_size, v.layer);
    o.color = v.color;
    o.plane_position = v.world_position.xy;
    float2 axis = (v.page_flags & kInstanceNegativeDet) != 0u ? -v.world_axes[0].xy : v.world_axes[0].xy;
    o.plane_axes = float4(axis / max(length(axis), 0.00001), v.world_axes[1].xy / max(length(v.world_axes[1].xy), 0.00001));
    o.plane_layers = v.layers;
    o.view_depth = -mul(gCamera.view, float4(v.world_position, 1.0)).z;
    o.cell = v.cell;
    o.border = v.border;
    o.tiling = float3(v.tiles, float(v.mode));
    o.rect_texels = v.rect_texels;
    return o;
}

// source: own, manual 46 "Lights, normals and shutters"
uint sprite_light_count() { return gCamera.local_shadows.w & 0xFFFFu; }
// source: own, manual 46 "Lights, normals and shutters"
uint sprite_edge_count() { return gCamera.local_shadows.w >> 16u; }
// Two by two determinant (source: own, manual 46 "Lights, normals and shutters")
float sprite_cross(float2 u, float2 v) { return u.x * v.y - u.y * v.x; }

// the bits set in the low nine; countbits has no form in GLSL ES 3.00
// source: own, manual 46 "Lights, normals and shutters"
uint sprite_samples_set(uint v) {
    v -= (v >> 1u) & 0x155u;
    v = (v & 0x333u) + ((v >> 2u) & 0x333u);
    return (v + (v >> 4u) + (v >> 8u)) & 0xFu;
}

// source: own, manual 46 "Lights, normals and shutters"
float sprite_visibility(float2 p, float2 ray, float radius, uint layers) {
    if (sprite_edge_count() == 0u) return 1.0;
    float2 offset = float2(-ray.y, ray.x) * (radius / max(length(ray), 0.00001));
    uint samples = radius > 0.0 ? 9u : 1u;
    uint blocked = 0u;
    for (uint j = 0u; j < sprite_edge_count(); ++j) {
        LightData edge = light_record(gCamera.light_count + sprite_light_count() + j);
        if ((asuint(edge.spot.z) & layers) == 0u) continue;
        float2 start = edge.position_range.xy - p;
        float2 span = edge.position_range.zw - edge.position_range.xy;
        float num = sprite_cross(start, span);
        for (uint k = 0u; k < samples; ++k) {
            float2 r = ray + (float(k) * 0.25 - 1.0) * offset;
            float denom = sprite_cross(r, span);
            if (abs(denom) < 0.000001) continue;
            float t = num / denom;
            float u = sprite_cross(start, r) / denom;
            if (t > 0.0001 && t < 1.0 && u >= 0.0 && u <= 1.0) blocked |= 1u << k;
        }
    }
    return 1.0 - float(sprite_samples_set(blocked)) / float(samples);
}

// source: own, manual 46 "Lights, normals and shutters"
float3 sprite_light(SpriteVOut i, Material m, float2 uv, float2 dx, float2 dy) {
    float3 n = float3(0.0, 0.0, 1.0);
    if (m.bump_map != 0u) {
        float2 xy = (sample_bindless_grad(m.bump_map, m.bump_sampler, uv, dx, dy).xy * 2.0 - 1.0) * m.normal_scale;
        n = normalize(float3(i.plane_axes.xy * xy.x + i.plane_axes.zw * xy.y, sqrt(max(0.000001, 1.0 - dot(xy, xy)))));
    }
    float3 sum = float3(0.0);
    bool lit = false;
    for (uint j = 0u; j < sprite_light_count(); ++j) {
        LightData l = light_record(gCamera.light_count + j);
        uint layers = asuint(l.spot.z) & i.plane_layers;
        if (layers == 0u) continue;
        lit = true;
        float reach = l.position_range.w;
        float2 ray = l.position_range.xy - i.plane_position;
        float2 dir = l.direction_type.xy;
        float falloff = 1.0;
        bool sun = l.direction_type.w < 0.5;
        if (sun) ray = -dir * reach;
        else {
            float d = length(ray);
            if (d >= reach) continue;
            float fade = 1.0 - dot(ray, ray) / (reach * reach);
            falloff = fade * fade;
            if (l.direction_type.w > 1.5 && d > 0.00001)
                falloff *= smoothstep(l.spot.x, l.spot.y, -dot(dir, ray) / d);
        }
        float3 incident = normalize(float3(sun ? -dir : ray, l.position_range.z));
        float diffuse = saturate(dot(n, incident)) * falloff;
        if (diffuse <= 0.0) continue;
        if (l.spot.w > 0.5) diffuse *= sprite_visibility(i.plane_position, ray, l.direction_type.z, layers);
        sum += l.color_intensity.rgb * (l.color_intensity.w * diffuse);
    }
    return lit ? sum : float3(1.0);
}

// source: own, manual 46 "Drawing sprites"
[shader("fragment")]
SpriteOut fsSprite(SpriteVOut i) {
    Material m = material_at(gPush.material);
    // the uv clamped to the rect inset by half a texel, so filtering never reads a neighbour's texels
    float2 half_texel = 0.5 / max(i.page.xy, float2(1.0, 1.0));
    float2 lo = i.rect.xy + half_texel, hi = i.rect.xy + i.rect.zw - half_texel;
    // Tiled samples with the unwrapped uv's derivatives, so a tile edge keeps the mip level of its neighbours
    float2 dx = material_gradient(ddx(i.uv)), dy = material_gradient(ddy(i.uv));
    float2 uv = i.uv;
    if (uint(i.tiling.z) == 2u) {
        float2 size = i.rect_texels;
        float2 c = float2(sprite_fold(i.cell.x, i.border.x, i.border.z, size.x, i.tiling.x), sprite_fold(i.cell.y, i.border.y, i.border.w, size.y, i.tiling.y));
        uv = i.rect.xy + float2(c.x, size.y - c.y) / i.page.xy;
    }
    uv = clamp(uv, min(lo, hi), max(lo, hi));
    float4 texel = float4(1.0, 1.0, 1.0, 1.0);
    if (m.base_map != 0u) texel = (m.features & kFeatureSpriteArray) != 0u ? sample_bindless_array_grad(m.base_map, m.sampler, uv, i.page.z, dx, dy) : sample_bindless_grad(m.base_map, m.sampler, uv, dx, dy);
    float4 c = texel * i.color * m.base_color;
    if (sprite_light_count() != 0u) c.rgb *= sprite_light(i, m, uv, dx, dy);
    SpriteOut o;
    // exposed once, no fog; a Multiply blend's colour stays a factor
    o.color = float4(blend_output(c.rgb * gCamera.position.w, m.flags), c.a);
#ifdef JAGE_FORWARD_MOTION
    // An empty texel of an alpha blend leaves the underlying motion intact.
    if (c.a == 0.0 && ((m.render_state & (1u << 20u)) == 0u || (m.render_state & 15u) == 4u)) discard;
    o.velocity = motion_out(i.clip_now, i.clip_prev, material_reactive(m, o.color));
    o.depth = i.view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = i.view_depth;
#endif
    return o;
}

// A sprite mask (manual 46): the sprite's quad and its alpha cutoff, word 12, which only a mask reads.
struct SpriteMaskVOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation float4 rect : TEXCOORD1;
    nointerpolation float3 page : TEXCOORD2;  // width, height, layer
    float4 color : COLOR0;
    float view_depth : TEXCOORD3;
    nointerpolation float cutoff : TEXCOORD4;
};

// source: own, manual 46 "Sprite masks"
[shader("vertex")]
SpriteMaskVOut vsSpriteMask(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, uint instance_id : SV_JageInstance) {
    uint entry = gPush.instance_base + instance_id;
    SpriteVertex v = sprite_vertex(entry, position.xy);
    SpriteMaskVOut o;
    o.position = v.clip;
    o.uv = v.uv;
    o.rect = v.rect;
    o.page = float3(v.page_size, v.layer);
    o.color = v.color;
    o.view_depth = -mul(gCamera.view, float4(v.world_position, 1.0)).z;
    // words 12 to 15 are the record's last 16 bytes of sprite words
    o.cutoff = unorm16(instance_words((instance_pair(entry * 8u).x & kVisibleIndex) * 16u + 112u).x);
    return o;
}

// Texels below the cutoff are outside the mask; the push and pop draws set the stencil and write no colour.
// source: own, manual 46 "Sprite masks"
[shader("fragment")]
SpriteOut fsSpriteMask(SpriteMaskVOut i) {
    Material m = material_at(gPush.material);
    float2 half_texel = 0.5 / max(i.page.xy, float2(1.0, 1.0));
    float2 lo = i.rect.xy + half_texel, hi = i.rect.xy + i.rect.zw - half_texel;
    float2 uv = clamp(i.uv, min(lo, hi), max(lo, hi)), dx = material_gradient(ddx(i.uv)), dy = material_gradient(ddy(i.uv));
    float alpha = 1.0;
    if (m.base_map != 0u) alpha = ((m.features & kFeatureSpriteArray) != 0u ? sample_bindless_array_grad(m.base_map, m.sampler, uv, i.page.z, dx, dy) : sample_bindless_grad(m.base_map, m.sampler, uv, dx, dy)).a;
    if (alpha * i.color.a < i.cutoff) discard;
    SpriteOut o;
    o.color = float4(0.0, 0.0, 0.0, 0.0);
#ifdef JAGE_FORWARD_MOTION
    o.velocity = float4(0.0, 0.0, 0.0, 0.0);
    o.depth = i.view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    o.depth = i.view_depth;
#endif
    return o;
}
