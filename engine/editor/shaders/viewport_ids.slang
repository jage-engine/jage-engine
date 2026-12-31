// source: own, manual 14 "Viewport"

// The editor viewport's id pass: per pixel the drawn store slot plus one, the selection mask and the view depth.
#define JAGE_SLOTS_2D 9
#define JAGE_SLOTS_ARRAY 4
#define JAGE_SLOTS_CUBE 1
import bindless;
import bindless_array;
import sprite_grid;

ByteAddressBuffer gStore;           // the draw's instance window (manual 15, "Instance store")
StructuredBuffer<uint> gSelected;   // the selected entities' store slots, ascending

// texture, sampler and array: a sprite run's page (its material's base map), sampled for the alpha test; base_alpha its base colour's;
// mask 1: a sprite mask's push or pop (cutoff in word 12), 2: the table's slots are left out, 4: only they draw; ground: the frame's linear depth, scaled
struct IdPush { float4x4 view_projection; uint base; uint record_step; uint selected; uint mask; uint texture; uint sampler; uint array; float base_alpha; uint ground; float ground_scale_x; float ground_scale_y; float ortho_near; float ortho_span; uint first_slot; };
ConstantBuffer<IdPush> gPush;

static const uint kEntryIndex = 0x1FFFFFFFu;
static const uint kRecordSteps = 15u;  // a 240-byte record in 16-byte steps

struct IdVaryings {
    float4 position : SV_Position;
    nointerpolation uint id : TEXCOORD0;
    nointerpolation uint selected : TEXCOORD1;
    float depth : TEXCOORD2;
};

struct IdTargets {
    uint id : SV_Target0;
    float mask : SV_Target1;
    float depth : SV_Target2;
};

float4x4 store_world(uint at) {
    float4 c0 = asfloat(gStore.Load4(at)), c1 = asfloat(gStore.Load4(at + 16u)), c2 = asfloat(gStore.Load4(at + 32u)), c3 = asfloat(gStore.Load4(at + 48u));
    return transpose(float4x4(c0, c1, c2, c3));
}

bool selected_slot(uint slot) {
    uint lo = 0u, hi = gPush.selected;
    while (lo < hi) {
        uint mid = (lo + hi) / 2u;
        uint s = gSelected[mid];
        if (s == slot) return true;
        if (s < slot) lo = mid + 1u; else hi = mid;
    }
    return false;
}

[shader("vertex")]
IdVaryings vsIds(float3 position : POSITION, uint instance_id : SV_InstanceID) {
    uint step = gStore.Load2((gPush.base + instance_id) * 8u).x & kEntryIndex;
    bool record = step >= gPush.record_step;
    uint slot = record ? gPush.first_slot + (step - gPush.record_step) / kRecordSteps : 0u;
    IdVaryings o;
    o.position = mul(gPush.view_projection, float4(mul(store_world(step * 16u), float4(position, 1.0)).xyz, 1.0));
    o.id = record ? slot + 1u : 0u;
    o.selected = record && selected_slot(slot) ? 1u : 0u;
    o.depth = gPush.ortho_span > 0.0 ? gPush.ortho_near + o.position.z * gPush.ortho_span : o.position.w;
    if ((gPush.mask & 2u) != 0u && o.selected != 0u) o.position = float4(2.0, 2.0, 2.0, 1.0);  // outside the view
    if ((gPush.mask & 4u) != 0u && o.selected == 0u) o.position = float4(2.0, 2.0, 2.0, 1.0);
    return o;
}

IdTargets id_targets(IdVaryings i) {
    IdTargets t;
    t.id = i.id;
    t.mask = i.selected != 0u ? 1.0 : 0.0;
    t.depth = i.depth;
    return t;
}

[shader("fragment")]
IdTargets fsIds(IdVaryings i) { return id_targets(i); }

// With a streamed world's terrain, which the pass does not draw: what lies behind the frame's surface picks nothing.
[shader("fragment")]
IdTargets fsIdsGround(IdVaryings i) {
#if JAGE_BINDLESS_SLOTS
    const float ground = load_bindless(gPush.ground, int3(int2(i.position.xy * float2(gPush.ground_scale_x, gPush.ground_scale_y)), 0)).r;
#else
    const float ground = bindless_texture(gPush.ground).Load(int3(int2(i.position.xy * float2(gPush.ground_scale_x, gPush.ground_scale_y)), 0)).r;
#endif
    if (i.depth > ground * 1.01 + 0.05) discard;
    return id_targets(i);
}

// Sprites (manual 46): the record's words 16 to 31 in place of its inverse transpose; a texel of alpha below 0.5 picks nothing.
struct IdSpriteVaryings {
    float4 position : SV_Position;
    nointerpolation uint id : TEXCOORD0;
    nointerpolation uint selected : TEXCOORD1;
    float depth : TEXCOORD2;
    float2 cell : TEXCOORD3;                       // texels from the rect's bottom-left, unwrapped for Tiled
    nointerpolation float4 rect : TEXCOORD4;       // texels: x, y from the page's top-left, width, height
    nointerpolation float4 border : TEXCOORD5;     // texels: left, bottom, right, top
    nointerpolation float4 page : TEXCOORD6;       // width, height, layer, the colour's alpha
    nointerpolation float3 tiling : TEXCOORD7;     // Tiled's repeats in x and y, the draw mode
    nointerpolation float cutoff : TEXCOORD8;      // a mask's alpha cutoff
};

float id_unorm16(uint v) { return float(v & 0xFFFFu) / 65535.0; }

[shader("vertex")]
IdSpriteVaryings vsIdsSprite(float3 position : POSITION, uint instance_id : SV_InstanceID) {
    uint step = gStore.Load2((gPush.base + instance_id) * 8u).x & kEntryIndex;
    bool record = step >= gPush.record_step;
    uint slot = record ? gPush.first_slot + (step - gPush.record_step) / kRecordSteps : 0u;
    uint w[16];
    for (uint q = 0u; q < 4u; ++q) {
        uint4 v = gStore.Load4(step * 16u + 64u + q * 16u);
        w[q * 4u] = v.x; w[q * 4u + 1u] = v.y; w[q * 4u + 2u] = v.z; w[q * 4u + 3u] = v.w;
    }
    uint mode = (w[3] >> 16u) & 3u;
    float2 size = float2(float(w[1] & 0xFFFFu), float(w[1] >> 16u));
    float4 border = float4(float(w[6] & 0xFFFFu), float(w[6] >> 16u), float(w[7] & 0xFFFFu), float(w[7] >> 16u));
    float2 tiles = mode == 2u ? float2(float(w[10]), float(w[11])) / 65536.0 : float2(1.0, 1.0);
    float2 local = position.xy;
    float2 cell = local * size;
    if (mode != 0u) {
        uint2 line = uint2(round(clamp(position.xy, 0.0, 1.0) * 3.0));
        float2 x = sprite_grid_line(line.x, id_unorm16(w[8]), id_unorm16(w[9]), border.x, border.z, size.x, tiles.x);
        float2 y = sprite_grid_line(line.y, id_unorm16(w[8] >> 16u), id_unorm16(w[9] >> 16u), border.y, border.w, size.y, tiles.y);
        local = float2(x.x, y.x);
        cell = float2(x.y, y.y);
    }
    IdSpriteVaryings o;
    o.position = mul(gPush.view_projection, float4(mul(store_world(step * 16u), float4(local, 0.0, 1.0)).xyz, 1.0));
    o.id = record ? slot + 1u : 0u;
    o.selected = record && selected_slot(slot) ? 1u : 0u;
    o.depth = gPush.ortho_span > 0.0 ? gPush.ortho_near + o.position.z * gPush.ortho_span : o.position.w;
    if ((gPush.mask & 2u) != 0u && o.selected != 0u) o.position = float4(2.0, 2.0, 2.0, 1.0);  // outside the view
    if ((gPush.mask & 4u) != 0u && o.selected == 0u) o.position = float4(2.0, 2.0, 2.0, 1.0);
    o.cell = cell;
    o.rect = float4(float(w[0] & 0xFFFFu), float(w[0] >> 16u), size);
    o.border = border;
    o.page = float4(float(w[2] & 0xFFFFu), float(w[2] >> 16u), float(w[3] & 0xFFFFu), id_unorm16(w[5] >> 16u));
    o.tiling = float3(tiles, float(mode));
    o.cutoff = id_unorm16(w[12]);
    return o;
}

[shader("fragment")]
IdTargets fsIdsSprite(IdSpriteVaryings i) {
    float2 page = max(i.page.xy, float2(1.0, 1.0));
    // the draw's sampling: the unwrapped uv's derivatives pick the level, the folded texel clamped half a texel into the rect
    float2 unwrapped = (i.rect.xy + float2(i.cell.x, i.rect.w - i.cell.y)) / page;
    float2 dx = ddx(unwrapped), dy = ddy(unwrapped);
    float2 c = i.cell;
    if (uint(i.tiling.z) == 2u) c = float2(sprite_fold(c.x, i.border.x, i.border.z, i.rect.z, i.tiling.x), sprite_fold(c.y, i.border.y, i.border.w, i.rect.w, i.tiling.y));
    float2 texel = clamp(i.rect.xy + float2(c.x, i.rect.w - c.y), i.rect.xy + 0.5, i.rect.xy + max(i.rect.zw - 0.5, float2(0.5, 0.5)));
    float2 uv = texel / page;
    float alpha = gPush.array != 0u ? sample_bindless_array_grad(gPush.texture, gPush.sampler, uv, i.page.z, dx, dy).a : sample_bindless_grad(gPush.texture, gPush.sampler, uv, dx, dy).a;
    if ((gPush.mask & 1u) != 0u ? alpha * i.page.w < i.cutoff : alpha * i.page.w * gPush.base_alpha < 0.5) discard;
    IdTargets t;
    t.id = i.id;
    t.mask = i.selected != 0u ? 1.0 : 0.0;
    t.depth = i.depth;
    return t;
}
