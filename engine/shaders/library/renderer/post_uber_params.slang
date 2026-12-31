// source: wronski2016, own, manual 15 "Post-processing volume stack"
// Uber pass parameters shared with the final FXAA pass; include after `import bindless; import post_common;`.

struct UberParams {
    float4 lut;          // 1 / lut width, 1 / lut height, lut height - 1, post exposure (linear)
    float4 user_lut;     // 1 / width, 1 / height, height - 1, contribution (0: off)
    float4 flags;        // x bits (1 bloom, 2 bloom hq, 4 grain, 8 lens distortion, 16 dithering, 32 custom grain texture), y chroma amount, z tonemap (0 none, 1 neutral, 2 aces, 3 filmic, 4 agx), w grading (0 LDR, 1 HDR)
    float4 bloom;        // intensity, tint (luminance-normalised linear)
    float4 bloom_size;   // bloom texture width, height; dirt intensity, 0
    float4 dirt;         // dirt scale xy, offset zw (cover fit)
    float4 vignette1;    // colour rgb, roundness (aspect when rounded, else 1)
    float4 vignette2;    // centre xy, intensity, smoothness
    float4 distortion1;  // centre in UV, axis multipliers
    float4 distortion2;  // field angle, twice its half-angle tangent, inverse zoom, signed intensity
    float4 grain;        // intensity, response, cell width in quarter pixels (custom: texture width), post time
    float4 filmic_abcd, filmic_ef_w_bias;  // the Filmic tonemapper's parameters (filmic_tonemap)
};
ConstantBuffer<UberParams> gParams;

// Applied once in the last pass, after any edge filtering.
float3 apply_grain_dither(float3 color, float2 pixel, float frame, uint flags, float4 grain, uint grain_tex, uint sampler) {
    if ((flags & 4u) != 0u) {
        float g;
        if ((flags & 32u) != 0u) {
            float2 tuv = frac(pixel / grain.z + float2(hash_cell(uint2(1u, 0u), asuint(grain.w)), hash_cell(uint2(0u, 1u), asuint(grain.w))));
            g = (sample_level(grain_tex, sampler, tuv, 0.0).a - 0.5) * 2.0;
        } else {
            // Integer pixel centres in quarter pixels give exact cell boundaries.
            uint2 cell = (uint2(pixel) * 4u + 2u) / max(uint(grain.z), 4u);
            g = (hash_cell(cell, asuint(grain.w)) - 0.5) * 2.0;
        }
        float headroom = 1.0 - saturate(luminance(color));
        color += color * g * grain.x * lerp(1.0, headroom * headroom, grain.y);
    }
    if ((flags & 16u) != 0u) {
        // Triangular noise spanning one 8-bit sRGB step in either direction.
        float n = 2.0 * gradient_noise(pixel, frame) - 1.0;
        n = sign(n) * (1.0 - sqrt(1.0 - abs(n)));
        color = max(srgb_to_linear(linear_to_srgb(color) + n / 255.0), 0.0);
    }
    return color;
}
