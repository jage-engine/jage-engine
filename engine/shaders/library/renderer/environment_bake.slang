// The environment bake (manual 15): full-screen passes with every sum in a fixed order, deterministic.
import bindless;
import sky;
import octahedral;
import light_limit;
#include "bindless_ops.slang"

struct BakePush {
    uint target_size;     // texels per side of the written region (with padding when padded)
    uint source;          // bindless index of the unpadded source octahedral map
    uint source_size;     // its mip 0 size
    uint source_mips;
    uint mip;             // the source mip being written (sky) or the output mip (convolution)
    uint origin_x, origin_y;  // the output region in the target (viewport origin)
    uint ambient_mode;    // 0 the map (Skybox), 1 three colours: sky, equator, ground (closed form), 3 flat
    float intensity;      // Skybox mode: RenderSettings.ambientIntensity; fsFade: the step's share
    uint scale;           // bindless index of the bake's scales (fsScale), 0 none; fsFade: the baked probe's texture
    uint scale_at;        // its texel: the raster's (fsSky), the reflection's (fsProjectSH); fsFade: the shown probe's texture
    uint pad2;
    float4 sky;           // trilight sky, flat colour (linear)
    float4 equator;
    float4 ground;
};
ConstantBuffer<BakePush> gPush;
ConstantBuffer<SkyParams> gSky;

struct FullOut { float4 position : SV_Position; };
// Clip triangle from vertex index (source: own, manual 15 "Renderer features")
[shader("vertex")]
FullOut vsMain(uint id : SV_VertexID) {
    FullOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
    return o;
}

// 1a. the sky at every texel centre of the octahedral raster at mip 0 size
// source: own, manual 15 "The bake, the shading and the skybox pass"
[shader("fragment")]
float4 fsSkyRaster(FullOut i) : SV_Target0 {
    SkyRay r = sky_ray(octahedral_decode(i.position.xy / float(gPush.target_size)));
    r.dx = ddx(r.dir);
    r.dy = ddy(r.dir);
    return float4(sky_radiance_baked(gSky, r), 1.0);
}

// 1b'. the raster's luminance in 32 x 32 blocks: x the largest, y the sum, z the texels
// source: bolduc2023, own, manual 15 "The bake, the shading and the skybox pass"
[shader("fragment")]
float4 fsScaleBlocks(FullOut i) : SV_Target0 {
    BindlessTexture2D raster = bindless_texture_ref(gPush.source);
    int size = int(gPush.source_size);
    int b = (size + 31) / 32;
    int2 o = (int2(i.position.xy) - int2(gPush.origin_x, 0)) * b;
    float top = 0.0, sum = 0.0, n = 0.0;
    for (int y = o.y; y < min(o.y + b, size); ++y)
        for (int x = o.x; x < min(o.x + b, size); ++x) {
            float l = dot(max(raster.Load(int3(x, y, 0)).rgb, float3(0.0, 0.0, 0.0)), float3(0.2126729, 0.7151522, 0.0721750));
            top = max(top, l); sum += l; n += 1.0;
        }
    return float4(top, sum, n, 1.0);
}

// 1b''. a raster's scale, a power of two that lifts a dim mean to 2^-10 for the half floats and keeps its brightest texel below 2^15
// source: own, manual 15 "The bake, the shading and the skybox pass"
[shader("fragment")]
float4 fsScale(FullOut i) : SV_Target0 {
    BindlessTexture2D blocks = bindless_texture_ref(gPush.source);
    float top = 0.0, sum = 0.0, n = 0.0;
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) { float4 v = blocks.Load(int3(x + 32 * int(gPush.origin_x), y, 0)); top = max(top, v.x); sum += v.y; n += v.z; }
    float mean = sum / max(n, 1.0);
    float lift = mean > 0.0 ? floor(-log2(mean)) - 10.0 : 24.0;
    float room = top > 0.0 ? floor(log2(32768.0 / top)) : 24.0;
    float s = ldexp(1.0, clamp(min(lift, room), 0.0, 24.0));
    return float4(s, 1.0 / s, mean, top);
}

// 1b. the unpadded source map: mip m averages each texel's footprint at mip 0 (up to 16 by 16 samples)
// source: own, manual 15 "The bake, the shading and the skybox pass"
[shader("fragment")]
float4 fsSky(FullOut i) : SV_Target0 {
    int2 texel = int2(i.position.xy) - int2(gPush.origin_x, gPush.origin_y);
    BindlessTexture2D raster = bindless_texture_ref(gPush.source);
    int size0 = int(gPush.source_size);
    uint n = min(1u << gPush.mip, 16u);
    float step = float(1u << gPush.mip) / float(n);
    float3 sum = float3(0.0, 0.0, 0.0);
    for (uint y = 0u; y < n; ++y)
        for (uint x = 0u; x < n; ++x) {
            float2 p = float2(texel) * float(1u << gPush.mip) + (float2(x, y) + 0.5) * step;
            int2 q = clamp(int2(floor(p)), int2(0, 0), int2(size0 - 1, size0 - 1));
            sum += raster.Load(int3(q, 0)).rgb;
        }
    float scale = gPush.scale != 0u ? bindless_load(gPush.scale, int3(int(gPush.scale_at), 0, 0)).x : 1.0;
    return float4(min(light_within(sum / float(n * n) * scale, kMostLight), float3(kMostLight)), 1.0);
}

// source: guy2026, own, manual 15 "Probe roughness"
float mip_to_perceptual_roughness(float mip) {
    return saturate(mip / 6.0);
}
// source: dammertz2012
float2 hammersley(uint i, uint n) {
    uint b = i;
    b = (b << 16u) | (b >> 16u);
    b = ((b & 0x55555555u) << 1u) | ((b & 0xAAAAAAAAu) >> 1u);
    b = ((b & 0x33333333u) << 2u) | ((b & 0xCCCCCCCCu) >> 2u);
    b = ((b & 0x0F0F0F0Fu) << 4u) | ((b & 0xF0F0F0F0u) >> 4u);
    b = ((b & 0x00FF00FFu) << 8u) | ((b & 0xFF00FF00u) >> 8u);
    return float2(float(i) / float(n), float(b) * 2.3283064365386963e-10);
}

// 2. the specular chain (manual 15): mip 0 the sky, mip m GGX-prefiltered (Walter et al. 2007), padded by one mirrored texel
// source: walter2007, karis2013, colbert2007, own, manual 15 "The bake, the shading and the skybox pass"
[shader("fragment")]
float4 fsConvolve(FullOut i) : SV_Target0 {
    int2 texel = int2(i.position.xy) - int2(gPush.origin_x, gPush.origin_y);
    uint inner = gPush.target_size - 2u;
    float2 uv = octahedral_repeat((float2(texel) - 0.5) / float(inner));
    float3 n = octahedral_decode(uv);
    float3 c = octahedral_sample(gPush.source, gPush.source_size, n, 0.0);
    if (gPush.mip != 0u) {
        float pr = mip_to_perceptual_roughness(float(gPush.mip));
        float a = pr * pr;
        float a2 = a * a;
        float3 up = abs(n.y) < 0.999 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0);
        float3 tx = normalize(cross(up, n));
        float3 ty = cross(n, tx);
        const uint kSamples = 256u;
        float texel_solid_angle = 4.0 * 3.14159265 / float(gPush.source_size * gPush.source_size);
        float3 sum = float3(0.0, 0.0, 0.0);
        float weight = 0.0;
        for (uint k = 0u; k < kSamples; ++k) {
            float2 xi = hammersley(k, kSamples);
            float phi = 2.0 * 3.14159265 * xi.x;
            float cos_theta = sqrt((1.0 - xi.y) / (1.0 + (a2 - 1.0) * xi.y));
            float sin_theta = sqrt(1.0 - cos_theta * cos_theta);
            float3 h = tx * (sin_theta * cos(phi)) + ty * (sin_theta * sin(phi)) + n * cos_theta;
            float3 l = 2.0 * dot(n, h) * h - n;
            float nol = dot(n, l);
            // filtered importance sampling: the source mip whose texel covers the sample's solid angle
            float d = cos_theta * cos_theta * (a2 - 1.0) + 1.0;
            float pdf = a2 / (3.14159265 * d * d) * 0.25;
            float sample_solid_angle = 1.0 / (float(kSamples) * pdf + 1e-6);
            float level = clamp(0.5 * log2(sample_solid_angle / texel_solid_angle) + 1.0, 0.0, float(gPush.source_mips - 1u));
            float w = max(nol, 0.0);
            sum += octahedral_sample(gPush.source, gPush.source_size, l, level) * w;
            weight += w;
        }
        c = sum / max(weight, 1e-6);
    }
    return float4(c, 1.0);
}

// 3b. one step of the shown chain towards the baked one: the blend takes `intensity` of it, each atlas with the scale beside its probe
// source: own, manual 15 "The bake, the shading and the skybox pass"
[shader("fragment")]
float4 fsFade(FullOut i) : SV_Target0 {
    float scale = bindless_load(gPush.scale, int3(7, 0, 0)).w / max(bindless_load(gPush.scale_at, int3(7, 0, 0)).w, 1e-20);
    return float4(min(light_within(bindless_load(gPush.source, int3(int2(i.position.xy), 0)).rgb * scale, 65000.0), float3(65000.0)), gPush.intensity);
}

// 4. the ambient probe after Ramamoorthi and Hanrahan 2001: nine SH bands of the sky times the clamped cosine, in seven RGBA32F texels, the scale in the eighth
// source: baskerville2024, ramamoorthi2001, sloan2008, own, manual 15 "The bake, the shading and the skybox pass"
[shader("fragment")]
float4 fsProjectSH(FullOut i) : SV_Target0 {
    uint out_index = uint(i.position.x) - gPush.origin_x;
    float4 scale = gPush.scale != 0u ? bindless_load(gPush.scale, int3(0, 0, 0)) : float4(1.0, 1.0, 0.0, 0.0);
    float4 reflection = gPush.scale != 0u ? bindless_load(gPush.scale, int3(int(gPush.scale_at), 0, 0)) : scale;
    if (out_index == 7u) return float4(scale.xy, reflection.xy);  // the sky's and the reflection's scales beside the probe
    float4 o[7];
    for (uint k = 0u; k < 7u; ++k) o[k] = float4(0.0, 0.0, 0.0, 0.0);
    if (gPush.ambient_mode == 3u) {
        o[0].w = gPush.sky.r; o[1].w = gPush.sky.g; o[2].w = gPush.sky.b;
        return o[min(out_index, 6u)];
    }
    if (gPush.ambient_mode == 1u) {
        float3 S = gPush.sky.rgb, E = gPush.equator.rgb, G = gPush.ground.rgb;
        float3 c0 = (S + 4.0 * E + G) / 6.0;
        float3 cy = 0.272165477 * (S - G);
        float3 c6 = (5.0 / 192.0) * (2.0 * E - S - G);
        float3 c8 = (5.0 / 64.0) * (2.0 * E - S - G);
        float3 constant = c0 - c6;
        o[0] = float4(0.0, cy.r, 0.0, constant.r); o[1] = float4(0.0, cy.g, 0.0, constant.g); o[2] = float4(0.0, cy.b, 0.0, constant.b);
        o[3] = float4(0.0, 0.0, 3.0 * c6.r, 0.0); o[4] = float4(0.0, 0.0, 3.0 * c6.g, 0.0); o[5] = float4(0.0, 0.0, 3.0 * c6.b, 0.0);
        o[6] = float4(c8, 1.0);
        return o[min(out_index, 6u)];
    }
    const uint kDirections = 2048u;
    float3 c[9];
    for (uint k = 0u; k < 9u; ++k) c[k] = float3(0.0, 0.0, 0.0);
    for (uint n = 0u; n < kDirections; ++n) {
        float y = 1.0 - (float(n) + 0.5) * 2.0 / float(kDirections);
        float r = sqrt(max(1.0 - y * y, 0.0));
        float phi = float(n) * 2.39996323;  // the golden angle
        float3 d = float3(cos(phi) * r, y, sin(phi) * r);
        float3 L = octahedral_sample(gPush.source, gPush.source_size, d, float(gPush.mip)) * (gPush.intensity * scale.y);
        c[0] += L * 0.282095;
        c[1] += L * 0.488603 * d.y;
        c[2] += L * 0.488603 * d.z;
        c[3] += L * 0.488603 * d.x;
        c[4] += L * 1.092548 * d.x * d.y;
        c[5] += L * 1.092548 * d.y * d.z;
        c[6] += L * 0.315392 * (3.0 * d.z * d.z - 1.0);
        c[7] += L * 1.092548 * d.x * d.z;
        c[8] += L * 0.546274 * (d.x * d.x - d.y * d.y);
    }
    float w = 4.0 * 3.14159265 / float(kDirections);
    // clamped-cosine convolution (pi, 2 pi / 3, pi / 4) over pi
    for (uint k = 0u; k < 9u; ++k) c[k] *= w * (k == 0u ? 1.0 : (k < 4u ? 2.0 / 3.0 : 0.25));
    // Sloan 2008's seven vectors: A = (x, y, z, constant), B = (xy, yz, zz, zx), C = x^2 - y^2
    float3 lin_x = c[3] * 0.488603, lin_y = c[1] * 0.488603, lin_z = c[2] * 0.488603;
    float3 constant = c[0] * 0.282095 - c[6] * 0.315392;
    float3 b_xy = c[4] * 1.092548, b_yz = c[5] * 1.092548, b_zz = c[6] * 0.315392 * 3.0, b_zx = c[7] * 1.092548;
    float3 c_xx = c[8] * 0.546274;
    o[0] = float4(lin_x.r, lin_y.r, lin_z.r, constant.r);
    o[1] = float4(lin_x.g, lin_y.g, lin_z.g, constant.g);
    o[2] = float4(lin_x.b, lin_y.b, lin_z.b, constant.b);
    o[3] = float4(b_xy.r, b_yz.r, b_zz.r, b_zx.r);
    o[4] = float4(b_xy.g, b_yz.g, b_zz.g, b_zx.g);
    o[5] = float4(b_xy.b, b_yz.b, b_zz.b, b_zx.b);
    o[6] = float4(c_xx, 1.0);
    return o[min(out_index, 6u)];
}
