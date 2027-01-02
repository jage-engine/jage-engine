// source: own, manual 15 "Stand-in surfaces"
// Shared by plain_lit.slang, plain_lit_terrain.slang and plain_lit_plants.slang (manual 15): one neutral grey, lit as Lit.
static const float3 kPlainGrey = float3(0.24, 0.24, 0.24);
static const float kPlainSmoothness = 0.2;

struct PlainOut {
    float4 color : SV_Target0;
#ifdef PLAIN_FADES
    uint samples : SV_Coverage;
#endif
#ifdef JAGE_FORWARD_MOTION
    float4 velocity : SV_Target1;
    float depth : SV_Target2;
#elif defined(JAGE_FORWARD_DEPTH)
    float depth : SV_Target1;
#endif
};
struct PlainDepthNormalsOut {
    float4 normal : SV_Target0;
    float depth : SV_Target1;
#ifdef JAGE_PREPASS_LAYERS
    float4 layers : SV_Target2;
#endif
};

float3 plain_normal(float3 n, bool front) {
    float3 up = dot(n, n) > 1e-8 ? normalize(n) : float3(0.0, 1.0, 0.0);
    return front ? up : -up;
}

PlainOut plain_lit(float3 at, float3 normal, float2 pixel, uint layers, uint probe, bool shadows, uint ssao, uint ssao_sampler, float4 clip_now, float4 clip_prev, uint ambient_word = 0u) {
    Surface s;
    s.position = at;
    s.normal = normal;
    s.geometric_normal = s.vertex_normal = normal;
    s.view = normalize(gCamera.projection[3][3] != 0.0 ? gCamera.view[2].xyz : gCamera.position.xyz - at);
    init_brdf(s, kPlainGrey, 0.0, float3(0.0, 0.0, 0.0), kPlainSmoothness, false);
    s.occlusion = 1.0;
    s.receive_shadows = shadows ? 1u : 0u;
    s.contact_shadow = 1u;
    float view_depth = -mul(gCamera.view, float4(at, 1.0)).z;
    if (ssao != 0xFFFFFFFFu) apply_screen_occlusion(s, screen_occlusion_texel(ssao, ssao_sampler, pixel, s, view_depth));
    s.ambient = local_ambient(ambient_word, normal);
    PlainOut r;
#ifdef JAGE_FORWARD_MOTION
    r.velocity = motion_out(clip_now, clip_prev, 0.0);
    r.depth = view_depth;
#elif defined(JAGE_FORWARD_DEPTH)
    r.depth = view_depth;
#endif
    float3 color = (shade_clustered(s, pixel, view_depth, layers) + global_illumination(s, 0u, pixel, view_depth, probe)) * gCamera.position.w;
    r.color = float4(ldr_display_transform(mix_fog(color, view_depth, at)), 1.0);
    return r;
}

PlainDepthNormalsOut plain_depth_normals(float3 at, float3 normal, uint layers) {
    PlainDepthNormalsOut o;
    o.normal = float4(normal, 1.0);
    o.depth = -mul(gCamera.view, float4(at, 1.0)).z;
#ifdef JAGE_PREPASS_LAYERS
    o.layers = layers_target(layers);
#endif
    return o;
}

// The material's own cutout where its record names the image, read `levels` finer as its own shader does: a card keeps its leaf
bool plain_cut(Material m, float2 uv, float levels) {
    return (m.flags & kFlagAlphaClip) != 0u && m.base_map != 0u && m.base_color.a * sample_bindless_bias(m.base_map, m.sampler, uv * m.tiling_offset.xy + m.tiling_offset.zw, levels).a < m.alpha_cutoff;
}
