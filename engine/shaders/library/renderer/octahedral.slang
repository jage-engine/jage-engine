// Octahedral direction maps of the environment and probe chains (Cigolle et al., JCGT 2014).
module octahedral;
import bindless;
#include "bindless_ops.slang"

// a square coordinate moved by t towards its quadrant's corner; a negative t moves it back
// source: cigolle2014
float fold_out(float c, float t) { return c + (c >= 0.0 ? t : -t); }
// unit direction to uv in 0..1: the upper half on the inner diamond, the lower half folded onto the corners
// source: cigolle2014
public float2 octahedral_encode(float3 direction) {
    float l1 = max(dot(abs(direction), float3(1.0, 1.0, 1.0)), 1e-6);
    float2 on_square = direction.xy / l1;
    float lower_half = saturate(-direction.z / l1);
    float2 folded = float2(fold_out(on_square.x, lower_half), fold_out(on_square.y, lower_half));
    return saturate(folded * 0.5 + 0.5);
}
// uv in 0..1 to a unit direction
// source: cigolle2014
public float3 octahedral_decode(float2 uv) {
    float2 square = uv * 2.0 - 1.0;
    float height = 1.0 - abs(square.x) - abs(square.y);
    float below = max(-height, 0.0);
    return normalize(float3(fold_out(square.x, -below), fold_out(square.y, -below), height));
}
// past one edge the coordinate mirrors at it and the other flips; past a corner both wrap (Engelhardt and Dachsbacher 2008)
// Wrap by one period. source: own, manual 07 "Shader arithmetic"
float wrap_once(float x) { return x < 0.0 ? x + 1.0 : x - 1.0; }
// Reflect about zero or one. source: own, manual 07 "Shader arithmetic"
float mirror_once(float x) { return x < 0.0 ? -x : 2.0 - x; }
// source: engelhardt2008, own, manual 15 "Octahedral seams"
public float2 octahedral_repeat(float2 uv) {
#if JAGE_TARGET_WGSL
    // selects, not branches: a loop body that repeats a coordinate keeps one path (manual 07, "Texture slots")
    const bool past_u = any(bool2(uv.x < 0.0, uv.x > 1.0)), past_v = any(bool2(uv.y < 0.0, uv.y > 1.0));
    const float2 wrapped = float2(select(uv.x < 0.0, uv.x + 1.0, uv.x - 1.0), select(uv.y < 0.0, uv.y + 1.0, uv.y - 1.0));
    const float2 mirrored = float2(select(uv.x < 0.0, -uv.x, 2.0 - uv.x), select(uv.y < 0.0, -uv.y, 2.0 - uv.y));
    float2 moved = select(past_v, float2(1.0 - uv.x, mirrored.y), uv);
    moved = select(past_u, float2(mirrored.x, 1.0 - uv.y), moved);
    return select(all(bool2(past_u, past_v)), wrapped, moved);
#else
    bool past_u = uv.x < 0.0 || uv.x > 1.0;
    bool past_v = uv.y < 0.0 || uv.y > 1.0;
    float2 moved = uv;
    if (past_u && past_v) moved = float2(wrap_once(uv.x), wrap_once(uv.y));
    else if (past_u) moved = float2(mirror_once(uv.x), 1.0 - uv.y);
    else if (past_v) moved = float2(1.0 - uv.x, mirror_once(uv.y));
    return moved;
#endif
}
// source: engelhardt2008, own, manual 15 "Octahedral seams"
float3 fetch_wrapped(BindlessTexture2D t, int size, int2 p, int mip) {
    float2 uv = octahedral_repeat((float2(p) + 0.5) / float(size));
    int2 q = clamp(int2(uv * float(size)), int2(0, 0), int2(size - 1, size - 1));
    return t.Load(int3(q, mip)).rgb;
}
// Bilinear interpolation. source: own, manual 07 "Shader arithmetic"
float3 bilinear(BindlessTexture2D t, int size, float2 uv, int mip) {
    float2 p = uv * float(size) - 0.5;
    int2 i = int2(floor(p));
    float2 f = p - float2(i);
    float3 a = fetch_wrapped(t, size, i, mip), b = fetch_wrapped(t, size, i + int2(1, 0), mip);
    float3 c = fetch_wrapped(t, size, i + int2(0, 1), mip), d = fetch_wrapped(t, size, i + int2(1, 1), mip);
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}
// trilinear sample of an unpadded octahedral map with mips (manual: octahedral wrap at the edges)
// source: own, manual 15 "Octahedral seams"
public float3 octahedral_sample(uint texture, uint size0, float3 dir, float level) {
    BindlessTexture2D t = bindless_texture_ref(texture);
    float2 uv = octahedral_encode(dir);
    int m0 = int(floor(level));
    float f = level - float(m0);
    int s0 = max(int(size0) >> m0, 1);
    float3 c0 = bilinear(t, s0, uv, m0);
    if (f <= 0.0) return c0;
    int s1 = max(int(size0) >> (m0 + 1), 1);
    return lerp(c0, bilinear(t, s1, uv, m0 + 1), f);
}
