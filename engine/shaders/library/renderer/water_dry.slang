// The volumes the ocean stays out of (manual 37, "Dry volumes"): DryVolumes::find of dry.hpp over the words the water renderer
// uploads. A point costs the nodes of a tree on its way down and the volumes of one leaf.
#ifndef JAGE_BANK_DRY
module water_dry;
import bindless;
import records;
#endif

public struct DryWords {
    public uint4 at;      // the index's buffer plus one (0: no volume), the fields', the lists' first word, the records' first row
    public float4 place;  // the render origin less the index's in x and z (xz), its height (y), one over the tree's side (w)
};

static const uint kNodeSide = 8u, kNodeWords = 64u, kMaxDepth = 6u;
static const uint kChild = 0x80000000u, kLast = 0x80000000u;
static const uint kMeshShape = 1u;

#ifdef JAGE_BANK_DRY
// The dry index and fields follow the banks in the probe table, in rows of 16 bytes.
uint4 bank_row(uint row) {  // source: own, manual 37 "Wet banks"
#if JAGE_RECORD_TEXTURES
    return record_load4(kRecordProbes, row * 16u);
#else
    RecordWords<11> data = reinterpret<RecordWords<11>>(gProbes[row / 11u]);
    return data.words[row % 11u];
#endif
}
uint4 index_row(DryWords d, uint row) { return bank_row(d.at.x + row); }  // source: own, manual 37 "Wet banks"
uint index_word(DryWords d, uint word) { return index_row(d, word >> 2u)[word & 3u]; }  // source: own, manual 37 "Wet banks"
uint field_word(DryWords d, uint word) { return bank_row(d.at.y + (word >> 2u))[word & 3u]; }  // source: own, manual 37 "Wet banks"
#elif JAGE_RECORD_TEXTURES
static const uint kRecordDryIndex = 8u, kRecordDryFields = 9u;
[vk::binding(kRecordDryIndex, 2)] public StructuredBuffer<uint> gDryIndex;
[vk::binding(kRecordDryFields, 2)] public StructuredBuffer<uint> gDryFields;
// source: own, manual 37 "How dry volumes work"
uint index_word(DryWords d, uint word) { return record_load(kRecordDryIndex, word * 4u); }
// source: own, manual 37 "How dry volumes work"
uint4 index_row(DryWords d, uint row) { return record_load4(kRecordDryIndex, row * 16u); }
// source: own, manual 37 "How dry volumes work"
uint field_word(DryWords d, uint word) { return record_load(kRecordDryFields, word * 4u); }
#elif JAGE_BINDLESS_SLOTS
public ByteAddressBuffer gDryIndex;
public ByteAddressBuffer gDryFields;
// source: own, manual 37 "How dry volumes work"
uint index_word(DryWords d, uint word) { return gDryIndex.Load(word * 4u); }
// source: own, manual 37 "How dry volumes work"
uint4 index_row(DryWords d, uint row) { return gDryIndex.Load4(row * 16u); }
// source: own, manual 37 "How dry volumes work"
uint field_word(DryWords d, uint word) { return gDryFields.Load(word * 4u); }
#else
// source: own, manual 37 "How dry volumes work"
uint index_word(DryWords d, uint word) { return bindless_buffer(d.at.x - 1u).Load(word * 4u); }
// source: own, manual 37 "How dry volumes work"
uint4 index_row(DryWords d, uint row) { return bindless_buffer(d.at.x - 1u).Load4(row * 16u); }
// source: own, manual 37 "How dry volumes work"
uint field_word(DryWords d, uint word) { return bindless_buffer(d.at.y - 1u).Load(word * 4u); }
#endif

// source: own, manual 37 "How dry volumes work"
float field_cell(DryWords d, uint first, uint cell) { return float((field_word(d, first + (cell >> 2u)) >> ((cell & 3u) * 8u)) & 0xFFu); }
// Bilinear interpolation (source: own, manual 37 "How dry volumes work")
float field_layer(DryWords d, uint first, uint4 at, float2 t) {
    float a = lerp(field_cell(d, first, at.x), field_cell(d, first, at.y), t.x);
    float b = lerp(field_cell(d, first, at.z), field_cell(d, first, at.w), t.x);
    return lerp(a, b, t.y);
}
// 0 to 255 at a point of a field's box, linear between its cells: a mesh's nodes lie on the box, a mask's texels inside it
// source: own, manual 37 "How dry volumes work"
float field_value(DryWords d, uint4 field, float3 p) {
    uint3 n = uint3(field.y & 0xFFFFu, field.y >> 16u, field.z);
    bool mesh = field.w == kMeshShape;
    float3 last = float3(n - 1u);
    float3 at = clamp(mesh ? p * last : p * float3(n) - 0.5, float3(0.0, 0.0, 0.0), last);
    uint3 lo = uint3(at), hi = min(lo + 1u, n - 1u);
    float3 t = at - float3(lo);
    uint first = (field.x - 1u) * 4u;
    uint4 cells = uint4(lo.x + n.x * n.y * lo.z, hi.x + n.x * n.y * lo.z, lo.x + n.x * n.y * hi.z, hi.x + n.x * n.y * hi.z);
    if (!mesh) return field_layer(d, first, cells, t.xz);
    return lerp(field_layer(d, first, cells + n.x * lo.y, t.xz), field_layer(d, first, cells + n.x * hi.y, t.xz), t.y);
}

// Horizontal visibility at the water's height. A raised bow blocks none of the rays.
float hull_shadow(DryWords d, uint4 field, float3 at, float3 dx, float3 dz, float reach) {  // source: own, manual 37 "How dry volumes work"
    float3 pad = reach * sqrt(dx * dx + dz * dz);
    if (any(at < -pad) || any(at > 1.0 + pad)) return 0.0;
    float3 centre = 0.5 - at;
    float2 axis = float2(dot(dx, centre), dot(dz, centre));
    axis *= rsqrt(max(dot(axis, axis), 1e-18));
    float3 inward = dx * axis.x + dz * axis.y;
    float3 side = dz * axis.x - dx * axis.y;
    float visibility = 0.0;
    for (int j = 0; j < 4; ++j) {
        float angle = (float(j) - 1.5) * 0.70;
        float3 probe = at + reach * (inward * cos(angle) + side * sin(angle));
        if (all(probe >= 0.0) && all(probe <= 1.0)) {
            float depth = field_value(d, field, probe) - 127.5;
            visibility += smoothstep(0.0, 115.0, depth);
        }
    }
    return visibility * 0.14;
}

bool dry_query<let HULL : bool>(DryWords d, float3 p, bool fresh, float reach, inout float shadow) {  // source: own, manual 37 "How dry volumes work"
    if (d.at.x == 0u) return false;
    float3 q = p + d.place.xyz;
    float2 uv = q.xz * d.place.w;
    if (!(uv.x >= 0.0 && uv.y >= 0.0 && uv.x < 1.0 && uv.y < 1.0)) return false;
    uint base = 0u, word = 0u;
    for (uint k = 0u; k < kMaxDepth; ++k) {
        uv *= float(kNodeSide);
        uint2 c = min(uint2(uv), uint2(kNodeSide - 1u, kNodeSide - 1u));
        uv -= float2(c);
        word = index_word(d, base + c.x + c.y * kNodeSide);
        if ((word & kChild) == 0u) break;
        base = (word & ~kChild) * kNodeWords;
    }
    if (word == 0u || (word & kChild) != 0u) return false;
    bool found = false;
    for (uint i = d.at.z + word - 1u; i < d.at.w * 4u; ++i) {
        uint entry = index_word(d, i);
        uint row = d.at.w + (entry & ~kLast) * 4u;
        float4 v = float4(q, 1.0);
        float4 x = asfloat(index_row(d, row)), y = asfloat(index_row(d, row + 1u)), z = asfloat(index_row(d, row + 2u));
        float3 at = float3(dot(x, v), dot(y, v), dot(z, v));
        bool inside = all(at >= 0.0) && all(at <= 1.0);
        if (inside || (HULL && reach > 0.0)) {
            uint4 field = index_row(d, row + 3u);
            bool hull = HULL && (field.w & 256u) != 0u;
            if (HULL) field.w &= 255u;
            if (!fresh || hull) {
                found = inside && (field.x == 0u || field_value(d, field, at) >= 127.5);
                if (hull && !found && field.w == kMeshShape && reach > 0.0)
                    shadow = max(shadow, hull_shadow(d, field, at, float3(x.x, y.x, z.x), float3(x.z, y.z, z.z), reach));
            }
        }
        if (found || (entry & kLast) != 0u) break;
    }
    return found;
}

// source: own, manual 37 "How dry volumes work"
public bool dry_contains(DryWords d, float3 p) {
    float unused = 0.0;
    return dry_query<false>(d, p, false, 0.0, unused);
}

public bool water_cut(DryWords d, float3 p, float level, bool fresh, float reach, out float shadow) {  // source: own, manual 37 "How dry volumes work"
    shadow = 0.0;
    if (dry_query<true>(d, p, fresh, reach, shadow)) return true;
    if (p.y <= level) return false;
    return dry_query<true>(d, float3(p.x, level, p.z), fresh, 0.0, shadow);
}
public bool water_dry_at(DryWords d, float3 p, float level, bool fresh) {  // source: own, manual 37 "How dry volumes work"
    float unused;
    return water_cut(d, p, level, fresh, 0.0, unused);
}

// No sea at a point: it lies in a volume, or over the sea level where the level does; both heights relative to the render origin.
// source: own, manual 37 "How dry volumes work"
public bool sea_dry(DryWords d, float3 p, float level) {
    return dry_contains(d, p) || (p.y > level && dry_contains(d, float3(p.x, level, p.z)));
}
