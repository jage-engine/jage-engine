// The traced reflections' parameters and the surface they start from (manual 15, "Traced reflections"); included after screen_frame.slang.
struct ReflectionFrame {
    float4 lobe;   // the roughness a ray is traced up to, the strength, the longest screen ray in metres, the thickness behind a depth
    uint4 steps;   // the screen ray's cells, the clipmap march's steps (0: no world trace), the neighbours reused, debug view
    uint4 probes;  // whether the frame blends probes by their boxes, whether it has any, whether surfaces show the cells' bounce
    uint4 surface; // the transparents' trace: source pixels a texel, its width and height, 1 for the water (what its screen pass left)
};
ConstantBuffer<ReflectionFrame> gReflect;
static const float kMirror = 0.05;  // perceptual roughness under which one mirror ray stands for the lobe

// The side of the square of texels that shares a ray at full size: the wider the lobe, the less a texel of its own shows.
// source: own, manual 15 "Traced reflections"
uint ray_side(float roughness) { return roughness >= 0.45 ? 2u : 1u; }
// the texel of a square that traces this frame: each in turn, beside squares at other steps of the round
// source: own, manual 15 "Traced reflections"
int2 ray_texel(int2 square, uint side) {
    uint turn = gScreen.grid.y + 5u * (uint(square.x) + 2u * uint(square.y));
    int2 at = int2(int((turn ^ (turn >> 1u)) & 1u), int(turn & 1u));
    return pass_texel(square * int(side) + at);
}

struct Reflector { bool traced; float3 position; float3 normal; float3 view; float roughness; float z; };
// the surface under a pixel, the decal buffers counted; `traced` false for the sky, skin and a lobe wider than the limit
// source: own, manual 15 "Traced reflections"
Reflector reflector(int2 px, float z, float4 normal, bool opaque = true) {
    Reflector s;
    s.z = z;
    s.traced = !screen_sky(z) && normal.a < 1.5;
    s.position = screen_point(px, z);
    s.normal = normalize(dot(normal.xyz, normal.xyz) > 0.0 ? normal.xyz : float3(0.0, 1.0, 0.0));
    s.roughness = mark_roughness(normal.a);
#if !JAGE_BINDLESS_SLOTS
    DecalBuffers d = decal_buffers(float2(px) + 0.5);
    if (opaque && d.active) {
        if (d.normal.a < 1.0) s.normal = normalize(under_decals(s.normal, d.normal));
        s.roughness = 1.0 - under_decals(1.0 - s.roughness, d.maos.a, d.maos.b);
    }
#endif
    s.view = screen_view(s.position);
    // a rim's interpolated normal turns away from the eye: it bends back, so the rim traces as the surface beside it
    float facing = dot(s.normal, s.view);
    if (facing < 0.02) s.normal = normalize(s.normal + s.view * (0.02 - facing));
    s.traced = s.traced && s.roughness < gReflect.lobe.x;
    return s;
}
// the share of a lobe the trace carries: all of it up to three quarters of the limit
// source: own, manual 15 "Traced reflections"
float lobe_share(float roughness) { return 1.0 - smoothstep(0.75 * gReflect.lobe.x, gReflect.lobe.x, roughness); }
// source: guy2026
float ggx_alpha(float roughness) { return max(roughness * roughness, 1e-3); }
// GGX's distribution times the height-correlated visibility and the light's cosine (Heitz 2014)
// source: walter2007, guy2026
float ggx_lobe(float alpha, float nol, float nov, float noh) {
    float a2 = alpha * alpha;
    float q = noh * noh * (a2 - 1.0) + 1.0;
    float smith = nol * sqrt(nov * nov * (1.0 - a2) + a2) + nov * sqrt(nol * nol * (1.0 - a2) + a2);
    return a2 / (3.14159265 * q * q) * 0.5 / max(smith, 1e-6) * nol;
}
