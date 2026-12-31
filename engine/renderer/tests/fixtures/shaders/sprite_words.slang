// Test entries: visible entry 0's sprite words and tangent frame as sprite.slang's public interface reads them, four words a texel.
// sprite.slang's split of the texture slots profile: a module reads the split of the entry's file (manual 07, "Texture slots")
#define JAGE_SLOTS_2D 9
#define JAGE_SLOTS_ARRAY 4
#define JAGE_SLOTS_CUBE 1
import sprite;

[shader("vertex")]
float4 vsSpriteWords(uint v : SV_VertexID) : SV_Position {
    float2 p = float2(float((v << 1u) & 2u), float(v & 2u));
    return float4(p * 2.0 - 1.0, 0.0, 1.0);
}

// Texel x of an RGBA32Uint target 7 texels wide: words 4x to 4x + 3 of the sixteen sprite words, then world_axes row by row as uint.
[shader("fragment")]
uint4 fsSpriteWords(float4 position : SV_Position) : SV_Target0 {
    uint w[16] = sprite_words(0u);
    SpriteVertex v = sprite_vertex(0u, float2(0.0, 0.0));
    uint o[28];
    for (uint i = 0u; i < 16u; ++i) o[i] = w[i];
    for (uint r = 0u; r < 3u; ++r)
        for (uint c = 0u; c < 3u; ++c) o[16u + r * 3u + c] = asuint(v.world_axes[r][c]);
    o[25] = 0u; o[26] = 0u; o[27] = 0u;
    uint t = min(uint(position.x), 6u) * 4u;
    return uint4(o[t], o[t + 1u], o[t + 2u], o[t + 3u]);
}
