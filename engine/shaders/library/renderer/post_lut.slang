// Colour grading strip for LDR and HDR (manual 15).
import bindless;
import post_common;
import records;

struct GradingParams {
    float4 lut;                 // height, 0.5 / width, 0.5 / height, height / (height - 1)
    float4 color_balance;       // LMS coefficients, w tonemap (0 none, 1 neutral, 2 aces, 3 filmic, 4 agx)
    float4 hue_sat_con;         // hue shift / 360, saturation / 100 + 1, contrast / 100 + 1, w mode (0 LDR, 1 HDR)
    float4 color_filter;        // linear
    float4 mixer_red, mixer_green, mixer_blue;
    float4 shadows, midtones, highlights;   // linear multipliers
    float4 sha_hi_limits;       // shadows start/end, highlights start/end
    float4 lift, gamma, gain;   // ASC CDL offset, power and slope
    float4 split_shadows, split_highlights;  // w balance / 100 on shadows
    float4 filmic_abcd, filmic_ef_w_bias;    // the Filmic tonemapper's parameters (filmic_tonemap)
};
ConstantBuffer<GradingParams> gParams;
#if JAGE_RECORD_TEXTURES
[vk::binding(7, 2)] StructuredBuffer<float> gCurves;
#define curve_at(i) asfloat(record_load(7u, (i) * 4u))
#else
StructuredBuffer<float> gCurves;
#define curve_at(i) gCurves[i]
#endif
// Master, red, green, blue, hue vs hue, hue vs saturation, saturation vs saturation, luminance vs saturation.
struct Push { uint pad0; uint pad1; uint pad2; uint pad3; };
ConstantBuffer<Push> gPush;

// Full-screen vertex. source: own, manual 07 "Shader arithmetic"
[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

// source: own, manual 15 "Grading strip"
float curve(uint which, float t) {
    float x = saturate(t) * 127.0;
    uint left = min(uint(x), 126u);
    uint index = which * 128u + left;
    return saturate(lerp(curve_at(index), curve_at(index + 1u), x - float(left)));
}

// source: own, manual 15 "Grading strip"
float working_luminance(float3 c, bool aces) { return aces ? ap1_luminance(c) : luminance(c); }

// Contrast control in the log encoding of the working space.
// source: unity2026-adjustments, aces2014, brendel2017, own, manual 15 "Grading strip"
float3 graded_contrast(float3 c, bool aces) {
    float slope = gParams.hue_sat_con.z;
    if (slope == 1.0) return c;
    if (aces) return acescc_decode(ACESCC_MID_GREY + slope * (acescc_encode(c) - ACESCC_MID_GREY));
    float pivot = linear_to_logc(float3(0.18)).x;
    return logc_to_linear(pivot + slope * (linear_to_logc(c) - pivot));
}

// source: own, manual 15 "Grading strip"
float range_weight(float start, float end, float y) {
    float lo = min(start, end);
    return smoothstep(lo, lo + max(abs(end - start), 1.0 / 127.0), y);
}

// Shadow and highlight limits. Keep overlapping contributions nonnegative.
// source: unity2026-tonal-ranges, own, manual 15 "Grading strip"
float3 tone_ranges(float3 c, bool aces) {
    float y = working_luminance(c, aces);
    float4 limits = gParams.sha_hi_limits;
    float low = 1.0 - range_weight(limits.x, limits.y, y);
    float high = range_weight(limits.z, limits.w, y);
    float3 mid = gParams.midtones.rgb;
    return c * (mid + (low * (gParams.shadows.rgb - mid) + high * (gParams.highlights.rgb - mid)) / max(1.0, low + high));
}

// Hue and saturation controls. All four curves select the input colour.
// source: unity2026-adjustments, unity2026-curves, own, manual 15 "Grading strip"
float3 hue_and_saturation(float3 c, bool aces) {
    float3 hsv = to_hsv(c, 0.0);
    float shift = gParams.hue_sat_con.x + (curve(4, hsv.x) - 0.5);
    float boost = 8.0 * curve(5, hsv.x) * curve(6, hsv.y) * curve(7, working_luminance(c, aces));
    hsv.x = wrap_hue(hsv.x + shift);
    float3 shifted = shift == 0.0 ? c : from_hsv(hsv);
    float y = working_luminance(shifted, aces);
    return max(0.0, shifted + (gParams.hue_sat_con.y * boost - 1.0) * (shifted - y));
}

// Shadow and highlight tints meet at middle grey. Balance favours one tint across the range.
// source: unity2026-split, sucan2023, own, manual 15 "Grading strip"
float3 split_toning(float3 c, float y) {
    float balance = clamp(gParams.split_shadows.w, -1.0, 1.0);
    float weight = lerp(y / (y + 0.18), step(0.0, balance), abs(balance));
    float3 tint = lerp(gParams.split_shadows.rgb, gParams.split_highlights.rgb, weight);
    return soft_light_blend(c, saturate(tint));
}

// Master and RGB curves on a bounded colour. Restore the input scale even at a white endpoint.
// source: unity2026-curves, lottes2016, own, manual 15 "Grading strip"
float3 finish_grade(float3 c, bool hdr, bool aces) {
    float3 bounded = hdr ? reversible_tonemap(c) : saturate(c);
    float3 tinted = split_toning(bounded, working_luminance(c, aces));
    float3 master = float3(curve(0, tinted.r), curve(0, tinted.g), curve(0, tinted.b));
    float3 rgb = float3(curve(1, master.r), curve(2, master.g), curve(3, master.b));
    return hdr ? rgb * (1.0 + max3(c)) : rgb;
}

// source: own, manual 15 "Grading strip"
float3 grade(float3 c, bool hdr, bool aces) {
    c = white_balance(c, gParams.color_balance.xyz);
    // ASC CDL FwdNoClamp (CLF specification). The mixer can use negative channels.
    float3 base = c * gParams.color_filter.rgb * gParams.gain.rgb + gParams.lift.rgb;
    c = select(base < 0.0, base, pow(max(base, 0.0), gParams.gamma.rgb));
    c = float3(dot(c, gParams.mixer_red.rgb), dot(c, gParams.mixer_green.rgb), dot(c, gParams.mixer_blue.rgb));
    if (aces) c = aces_to_ap1(srgb_to_aces(c));
    c = max(0.0, graded_contrast(max(c, 0.0), aces));
    c = tone_ranges(c, aces);
    c = hue_and_saturation(c, aces);
    c = finish_grade(c, hdr, aces);
    if (!hdr) return c;
    float mode = gParams.color_balance.w;
    if (mode > 3.5) return agx_tonemap(c);
    if (mode > 2.5) return filmic_tonemap(c, gParams.filmic_abcd, gParams.filmic_ef_w_bias);
    if (mode > 1.5) return aces_tonemap(ap1_to_aces(c));
    if (mode > 0.5) return linear_to_logc(c);
    return min(c, 65504.0);
}

// source: own, manual 15 "Grading strip"
[shader("fragment")]
float4 fsMain(FullscreenOut i) : SV_Target0 {
    bool hdr = gParams.hue_sat_con.w > 0.5;
    bool aces = hdr && abs(gParams.color_balance.w - 2.0) < 0.5;
    float3 c = strip_lut_colour(i.uv, gParams.lut);
    return float4(grade(hdr ? logc_to_linear(c) : c, hdr, aces), 1.0);
}
