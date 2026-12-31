// The world-space terrain sample as a fragment stage: csTerrainSampleAt's answer where compute writes no buffer (manual 42).
// the terrain family's split of the GL device's texture units: the pass draws with the terrain material's window (manual 07, "Texture slots")
#define JAGE_SLOTS_2D 6
#define JAGE_SLOTS_ARRAY 6
#define JAGE_SLOTS_CUBE 1
#define JAGE_SLOTS_3D 1
import records;
import terrain_sample;

// block + 1, gradient, count, the slots profile's handles (layer array, colour map, image), then x, y and z a point from word 8
#if JAGE_RECORD_TEXTURES
[vk::binding(8, 2)] StructuredBuffer<uint> gSampleProbe;
#define probe_word(i) record_load(8u, (i) * 4u)
#else
StructuredBuffer<uint> gSampleProbe;
#define probe_word(i) gSampleProbe[i]
#endif

// source: own, manual 42 "Sampling the surface from a mesh graph"
[shader("vertex")]
float4 vsTerrainSampleProbe(uint v : SV_VertexID) : SV_Position {
    float2 p = float2(float((v << 1u) & 2u), float(v & 2u));
    return float4(p * 2.0 - 1.0, 0.0, 1.0);
}

// Point x / 4 + 32 (y / 2) into a block of 4 x 2 texels, so no 2 x 2 quad holds two points and a neighbour's position enters no level:
// three texels of a row are source, height and albedo, then the normal, smoothness and valid
[shader("fragment")]  // source: own, manual 42 "Sampling the surface from a mesh graph"
uint4 fsTerrainSampleAt(float4 position : SV_Position) : SV_Target0 {
    uint part = uint(position.x) % 4u;
    uint e = uint(position.x) / 4u + (uint(position.y) / 2u) * 32u;
    if (part == 3u || e >= probe_word(2u)) return uint4(0u, 0u, 0u, 0u);
    uint block = probe_word(0u);
    float g = asfloat(probe_word(1u));
    uint at = 8u + e * 3u;
    float3 pos = float3(asfloat(probe_word(at)), asfloat(probe_word(at + 1u)), asfloat(probe_word(at + 2u)));
    uint mode = terrain_sample_mode(block);
    TerrainSampleSite site = terrain_sample_locate(block, pos);
    float4 v0 = float4(0.0, -1.0e9, 0.5, 0.5), v1 = float4(0.5, 0.0, 1.0, 0.0), v2 = float4(0.0, 0.0, 0.0, 0.0);
    if (mode != 0u && site.source != 0u) {
        terrain_sample_textures(probe_word(3u), probe_word(4u), probe_word(5u));
        TerrainSurfaceOut o = terrain_sample_surface(block, site, pos.xz, float2(g, 0.0), float2(0.0, g), 0.0);
        v0 = float4(float(site.source), site.height, o.albedo.x, o.albedo.y);
        v1 = float4(o.albedo.z, o.normal.x, o.normal.y, o.normal.z);
        v2 = float4(o.smoothness, (site.source == 2u && mode == 2u) ? 1.0 : 0.0, 0.0, 0.0);
    }
    return asuint(part == 0u ? v0 : (part == 1u ? v1 : v2));
}
