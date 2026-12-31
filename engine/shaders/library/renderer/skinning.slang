// GPU skinning: linear blend skinning of a bind pose into a per-instance vertex buffer (the velocity pass is skinned_velocity.slang).
// csSkin writes the buffer from compute; vsSkin is the same skinning as a vertex stage whose outputs vertex capture stores.
import records;

// source: GpuVertex (16 words); weights: four uint of joint pairs, then eight float weights; palette: three float4 rows per joint
#if JAGE_RECORD_TEXTURES
[vk::binding(7, 2)] StructuredBuffer<uint> gSkinSource;
[vk::binding(8, 2)] StructuredBuffer<uint> gSkinWeights;
[vk::binding(9, 2)] StructuredBuffer<float4> gSkinPalette;
#define skin_source_at(i) record_load(7u, (i) * 4u)
#define skin_weight_at(i) record_load(8u, (i) * 4u)
#define skin_palette_at(i) asfloat(record_load4(9u, (i) * 16u))
#else
StructuredBuffer<uint> gSkinSource;
StructuredBuffer<uint> gSkinWeights;
StructuredBuffer<float4> gSkinPalette;
#define skin_source_at(i) gSkinSource[i]
#define skin_weight_at(i) gSkinWeights[i]
#define skin_palette_at(i) gSkinPalette[i]
#endif

struct SkinPush { uint vertex_count; uint influences; uint palette_base; uint morph; };
ConstantBuffer<SkinPush> gPush;

// source: own, manual 15 "Skinned meshes"
float3x4 palette_matrix(uint joint) {
    uint b = (gPush.palette_base + joint) * 3u;
    return float3x4(skin_palette_at(b), skin_palette_at(b + 1u), skin_palette_at(b + 2u));
}

// source: own, manual 15 "Blend shapes before skinning"
float3 shape_vector(uint i) {
    return float3(asfloat(skin_weight_at(i)), asfloat(skin_weight_at(i + 1u)), asfloat(skin_weight_at(i + 2u)));
}

// source: khronos2017, own, manual 15 "Blend shapes before skinning"
void morph_vertex(uint v, inout float3 p, inout float3 n, inout float4 t) {
    uint header = min(gPush.morph - 1u, gPush.morph);  // bounded: a compiler may read it where morph is 0
    uint count = min(uint(skin_palette_at(header).x), 65536u);
    for (uint k = 0u; k < count; ++k) {
        float4 frame = skin_palette_at(gPush.morph + k);
        uint base = uint(frame.x) + (uint(frame.w) << 16u);
        uint lo = 0u, hi = uint(frame.y);
        while (lo < hi) {
            uint mid = lo + ((hi - lo) >> 1u);
            uint word = base + mid * 10u;
            uint index = skin_weight_at(word);
            if (index == v) {
                p += frame.z * shape_vector(word + 1u);
                n += frame.z * shape_vector(word + 4u);
                t.xyz += frame.z * shape_vector(word + 7u);
                break;
            }
            if (index < v) lo = mid + 1u;
            else hi = mid;
        }
    }
    if (length(n) > 1e-12) n = normalize(n);
    if (length(t.xyz) > 1e-12) t.xyz = normalize(t.xyz);
}

// vertex v skinned: one GpuVertex in four words
struct SkinWords { uint4 w0; uint4 w1; uint4 w2; uint4 w3; };
// source: kavan2014, own, manual 15 "Skinned meshes"
SkinWords skin_vertex(uint v) {
    uint s = v * 16u;
    uint w = v * 12u;
    float3x4 m = float3x4(0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
    float total = 0.0;
    for (uint k = 0u; k < gPush.influences; ++k) {
        float weight = asfloat(skin_weight_at(w + 4u + k));
        if (weight <= 0.0) continue;
        uint pair = skin_weight_at(w + (k >> 1u));
        uint joint = (k & 1u) != 0u ? (pair >> 16u) : (pair & 0xFFFFu);
        m += palette_matrix(joint) * weight;
        total += weight;
    }
    // the influences used (a quality below the imported count drops some) sum to one again
    if (total <= 0.0) m = float3x4(1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0);
    else m = m * (1.0 / total);
    float3 p = float3(asfloat(skin_source_at(s)), asfloat(skin_source_at(s + 1u)), asfloat(skin_source_at(s + 2u)));
    float3 n = float3(asfloat(skin_source_at(s + 3u)), asfloat(skin_source_at(s + 4u)), asfloat(skin_source_at(s + 5u)));
    float4 t = float4(asfloat(skin_source_at(s + 6u)), asfloat(skin_source_at(s + 7u)), asfloat(skin_source_at(s + 8u)), asfloat(skin_source_at(s + 9u)));
    if (gPush.morph != 0u) morph_vertex(v, p, n, t);
    float3 sp = mul(m, float4(p, 1.0));
    float3x3 r = float3x3(m[0].xyz, m[1].xyz, m[2].xyz);
    float3 sn = mul(r, n);
    float3 st = mul(r, t.xyz);
    float ln = length(sn), lt = length(st);
    sn = ln > 1e-12 ? sn / ln : n;
    st = lt > 1e-12 ? st / lt : t.xyz;
    SkinWords o;
    o.w0 = uint4(asuint(sp.x), asuint(sp.y), asuint(sp.z), asuint(sn.x));
    o.w1 = uint4(asuint(sn.y), asuint(sn.z), asuint(st.x), asuint(st.y));
    o.w2 = uint4(asuint(st.z), asuint(t.w), skin_source_at(s + 10u), skin_source_at(s + 11u));
    o.w3 = uint4(skin_source_at(s + 12u), skin_source_at(s + 13u), skin_source_at(s + 14u), skin_source_at(s + 15u));
    return o;
}

RWStructuredBuffer<uint> gSkinOut;

// source: own, manual 15 "Skinned meshes"
[shader("compute")]
[numthreads(64, 1, 1)]
void csSkin(uint3 id : SV_DispatchThreadID) {
    uint v = id.x;
    if (v >= gPush.vertex_count) return;
    SkinWords o = skin_vertex(v);
    uint4 w[4] = { o.w0, o.w1, o.w2, o.w3 };
    for (uint k = 0u; k < 16u; ++k) gSkinOut[v * 16u + k] = w[k >> 2u][k & 3u];
}

// the four outputs vertex capture stores, interleaved: one GpuVertex
struct SkinCapture {
    float4 position : SV_Position;
    nointerpolation uint4 w0 : TEXCOORD0;
    nointerpolation uint4 w1 : TEXCOORD1;
    nointerpolation uint4 w2 : TEXCOORD2;
    nointerpolation uint4 w3 : TEXCOORD3;
};

// source: own, manual 15 "Skinning without compute buffers"
[shader("vertex")]
SkinCapture vsSkin(uint vertex : SV_VertexID) {
    SkinWords w = skin_vertex(vertex);
    SkinCapture o;
    o.position = float4(0.0, 0.0, 0.0, 1.0);
    o.w0 = w.w0; o.w1 = w.w1; o.w2 = w.w2; o.w3 = w.w3;
    return o;
}
