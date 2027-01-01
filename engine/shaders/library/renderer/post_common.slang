// Shared post-processing pieces: the full-screen triangle and colour transforms (manual 15).
module post_common;
import bindless;
__exported import cell_hash;
__exported import light_limit;

public struct FullscreenOut { public float4 position : SV_Position; public float2 uv : TEXCOORD0; };

// one triangle covering the screen, uv (0,0) top-left
// Screen triangle and UVs from vertex index. source: own, manual 07 "Shader arithmetic"
public FullscreenOut fullscreen_vertex(uint id) {
    FullscreenOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
    o.position.y = -o.position.y;
    o.uv = p;
    return o;
}

// Sample at the given level. source: own, manual 07 "Shader arithmetic"
public float4 sample_level(uint texture, uint sampler, float2 uv, float level) { return sample_bindless_level(texture, sampler, uv, level); }

// Largest of three channels. source: own, manual 07 "Shader arithmetic"
public float max3(float3 c) { return max(c.r, max(c.g, c.b)); }
// Smallest of three channels. source: own, manual 07 "Shader arithmetic"
public float min3(float3 c) { return min(c.r, min(c.g, c.b)); }
// Y rows of linear sRGB (IEC 61966-2-1) and of AP1 (ACES S-2014-004) to XYZ
static const float3 REC709_Y = float3(0.2126729, 0.7151522, 0.0721750);
static const float3 AP1_Y = float3(0.2722287168, 0.6740817658, 0.0536895174);
// source: selan2012
public float luminance(float3 c) { return dot(REC709_Y, c); }
// source: aces2014, own, manual 15 "Grading strip"
public float ap1_luminance(float3 c) { return dot(AP1_Y, c); }

// sRGB transfer functions
// source: w3c2026
public float3 srgb_to_linear(float3 c) {
    float3 curved = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return select(c > 0.04045, curved, c / 12.92);
}
// source: w3c2026
public float3 linear_to_srgb(float3 c) {
    float3 curved = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return select(c > 0.0031308, curved, 12.92 * c);
}

// ARRI LogC for EI 1000, the log segment only
static const float LOGC_SLOPE = 5.555556, LOGC_OFFSET = 0.047996, LOGC_SCALE = 0.244161, LOGC_BIAS = 0.386036;
// source: brendel2017
public float3 linear_to_logc(float3 x) { return LOGC_BIAS + LOGC_SCALE * log10(LOGC_SLOPE * x + LOGC_OFFSET); }
// source: brendel2017
public float3 logc_to_linear(float3 x) { return (pow(10.0, (x - LOGC_BIAS) / LOGC_SCALE) - LOGC_OFFSET) / LOGC_SLOPE; }

// CAT02 times the sRGB primary matrix, and its inverse.
static const float3x3 SRGB_TO_LMS = float3x3(
    0.3904103697, 0.5499170361, 0.0089037189,
    0.0709144641, 0.9631295792, 0.0013584187,
    0.0231389900, 0.1280151935, 0.9362765764);
static const float3x3 LMS_TO_SRGB = float3x3(
    2.8587654637, -1.6289668532, -0.0248226065,
    -0.2104295573, 1.1583880302, 0.0003204498,
    -0.0418794681, -0.1181260141, 1.0686301173);
// source: moroney2002, w3c2026, own, manual 15 "Grading strip"
public float3 white_balance(float3 c, float3 cone_gain) {
    return c + mul(LMS_TO_SRGB, (cone_gain - 1.0) * mul(SRGB_TO_LMS, c));
}

// Hexcone HSV. Grading uses zero bias and handles grey separately.
// source: own, manual 15 "Grading strip"
public float3 to_hsv(float3 c, float bias = 1e-4) {
    float top = max3(c);
    float chroma = top - min3(c);
    if (bias == 0.0 && chroma == 0.0) return float3(0.0, 0.0, top);
    float k = 6.0 * chroma + bias;
    float hue;
    if (c.r >= max(c.g, c.b)) {
        hue = (c.g - c.b) / k;
        if (hue < 0.0) hue += 1.0;
    } else if (c.g >= c.b) {
        hue = 1.0 / 3.0 + (c.b - c.r) / k;
    } else {
        hue = 2.0 / 3.0 + (c.r - c.g) / k;
    }
    return float3(hue, chroma / (top + bias), top);
}
// source: taylor2014
public float3 from_hsv(float3 hsv) {
    float3 ramp = abs(frac(hsv.x + float3(1.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0);
    return hsv.z * lerp(float3(1.0, 1.0, 1.0), saturate(ramp - 1.0), hsv.y);
}
// Fraction of a turn. source: own, manual 07 "Shader arithmetic"
public float wrap_hue(float h) { return frac(h); }

// soft light of base a under blend b
// source: sucan2023
public float3 soft_light_blend(float3 a, float3 b) {
    float3 dark = 2.0 * a * b + a * a * (1.0 - 2.0 * b);
    float3 light = sqrt(a) * (2.0 * b - 1.0) + 2.0 * a * (1.0 - b);
    return select(b < 0.5, dark, light);
}

// Lottes' peak-based compression
// source: lottes2016
public float3 reversible_tonemap(float3 c) { return c / (1.0 + max3(c)); }

// matrices derived from the primaries of ACES S-2014-004 and IEC 61966-2-1, Bradford adaptation
static const float3x3 REC709_TO_AP0 = float3x3(
    0.4396329819, 0.3829886982, 0.1773783199,
    0.0897764430, 0.8134394287, 0.0967841283,
    0.0175411704, 0.1115465533, 0.8709122763);
static const float3x3 AP0_TO_AP1 = float3x3(
    1.4514393161, -0.2365107469, -0.2149285693,
    -0.0765537734, 1.1762296998, -0.0996759264,
    0.0083161484, -0.0060324498, 0.9977163014);
static const float3x3 AP1_TO_AP0 = float3x3(
    0.6954522414, 0.1406786965, 0.1638690622,
    0.0447945634, 0.8596711185, 0.0955343182,
    -0.0055258826, 0.0040252103, 1.0015006723);
static const float3x3 AP1_TO_XYZ = float3x3(
    0.6624541811, 0.1340042065, 0.1561876870,
    0.2722287168, 0.6740817658, 0.0536895174,
    -0.0055746495, 0.0040607335, 1.0103391003);
static const float3x3 XYZ_TO_AP1 = float3x3(
    1.6410233797, -0.3248032942, -0.2364246952,
    -0.6636628587, 1.6153315917, 0.0167563477,
    0.0117218943, -0.0082844420, 0.9883948585);
static const float3x3 XYZ_TO_REC709 = float3x3(
    3.2409699419, -1.5373831776, -0.4986107603,
    -0.9692436363, 1.8759675015, 0.0415550574,
    0.0556300797, -0.2039769589, 1.0569715142);
static const float3x3 D60_TO_D65 = float3x3(
    0.9872240087, -0.0061132286, 0.0159532883,
    -0.0075983718, 1.0018614847, 0.0053300358,
    0.0030725771, -0.0050959615, 1.0816806031);
// source: w3c2026, aces2014, own, manual 15 "Grading strip"
public float3 srgb_to_aces(float3 c) { return mul(REC709_TO_AP0, c); }
// source: aces2014
public float3 aces_to_ap1(float3 aces) { return mul(AP0_TO_AP1, aces); }
// source: aces2014
public float3 ap1_to_aces(float3 ap1) { return mul(AP1_TO_AP0, ap1); }

// the ACEScc curve of S-2014-003 per component, mid grey the ACEScc of 0.18
static const float HALF_FLOAT_MAX = 65504.0;
public static const float ACESCC_MID_GREY = (log2(0.18) + 9.72) / 17.52;
// source: aces2014
public float3 acescc_encode(float3 v) {
    float3 x = max(v, 0.0);
    float3 toe = exp2(-16.0) + 0.5 * x;
    return (log2(select(x < exp2(-15.0), toe, x)) + 9.72) / 17.52;
}
// source: aces2014
public float3 acescc_decode(float3 cc) {
    float3 lin = exp2(cc * 17.52 - 9.72);
    float3 toe = 2.0 * (lin - exp2(-16.0));
    float3 body = select(cc < (log2(HALF_FLOAT_MAX) + 9.72) / 17.52, lin, float3(HALF_FLOAT_MAX));
    return select(cc < (9.72 - 15.0) / 17.52, toe, body);
}

// ACES saturation, the luminance proxy yc and hue in degrees
// source: aces-dev
float aces_saturation(float3 c) {
    float top = max3(c), bottom = min3(c);
    return (max(top, 1e-10) - max(bottom, 1e-10)) / max(top, 1e-2);
}
// source: aces-dev
float aces_yc(float3 c) {
    float chroma = sqrt(max(c.b * (c.b - c.g) + c.g * (c.g - c.r) + c.r * (c.r - c.b), 0.0));
    return (c.r + c.g + c.b + 1.75 * chroma) / 3.0;
}
// source: aces-dev
float aces_hue_degrees(float3 c) {
    if (c.r == c.g && c.g == c.b) return 0.0;
    float h = degrees(atan2(sqrt(3.0) * (c.g - c.b), 2.0 * c.r - c.g - c.b));
    return h < 0.0 ? h + 360.0 : h;
}
// source: aces-dev
float centred_hue(float hue, float centre) {
    float d = hue - centre;
    if (d < -180.0) return d + 360.0;
    return d > 180.0 ? d - 360.0 : d;
}
// a sigmoid from 0 at x = -2 to 1 at x = 2
// source: aces-dev
float sigmoid_weight(float x) {
    float t = max(1.0 - abs(0.5 * x), 0.0);
    return 0.5 * (1.0 + sign(x) * (1.0 - t * t));
}
// source: aces-dev
float glow_gain(float yc, float gain, float mid) {
    if (yc <= mid * 2.0 / 3.0) return gain;
    if (yc >= 2.0 * mid) return 0.0;
    return gain * (mid / yc - 0.5);
}

// xyY for the dim surround step; the sum is floored because the fitted curve dips below zero near black
// Normalize XYZ by its sum and retain Y. source: own, manual 07 "Shader arithmetic"
float3 xyz_to_xyy(float3 xyz) {
    float sum = max(xyz.x + xyz.y + xyz.z, 1e-10);
    return float3(xyz.x / sum, xyz.y / sum, xyz.y);
}
// Scale chromaticity by luminance. source: own, manual 07 "Shader arithmetic"
float3 xyy_to_xyz(float3 v) {
    float scale = v.z / max(v.y, 1e-10);
    return float3(v.x * scale, v.z, (1.0 - v.x - v.y) * scale);
}
// source: aces-dev
float3 dim_surround(float3 ap1) {
    float3 v = xyz_to_xyy(mul(AP1_TO_XYZ, ap1));
    v.z = pow(max(v.z, 0.0), 0.9811);
    return mul(XYZ_TO_AP1, xyy_to_xyz(v));
}

// Hill's fit between the ACES rendering and dim surround steps
// source: hill-aces-fit
float3 rrt_odt_fit(float3 x) { return (x * (x + 0.0245786) - 0.000090537) / (x * (0.983729 * x + 0.4329510) + 0.238081); }
// source: aces-dev, hill-aces-fit
public float3 aces_tonemap(float3 aces) {
    float sat = aces_saturation(aces);
    aces *= 1.0 + glow_gain(aces_yc(aces), 0.05 * sigmoid_weight((sat - 0.4) / 0.2), 0.08);
    float red_band = smoothstep(0.0, 1.0, 1.0 - abs(2.0 * centred_hue(aces_hue_degrees(aces), 0.0) / 135.0));
    aces.r += red_band * red_band * sat * (0.03 - aces.r) * (1.0 - 0.82);
    float3 ap1 = max(aces_to_ap1(aces), 0.0);
    ap1 = lerp(ap1_luminance(ap1).xxx, ap1, 0.96);
    float3 cv = dim_surround(rrt_odt_fit(ap1));
    cv = lerp(ap1_luminance(cv).xxx, cv, 0.93);
    return mul(XYZ_TO_REC709, mul(D60_TO_D65, mul(AP1_TO_XYZ, cv)));
}

// JAGE's Neutral: Khronos PBR Neutral (manual 15: compression from 0.76, desaturation 0.15)
// source: khronos-pbr-neutral
public float3 neutral_tonemap(float3 c) {
    c = max(c, 0.0);
    const float start = 0.8 - 0.04, desaturation = 0.15;
    float x = min(c.r, min(c.g, c.b));
    c -= x < 0.08 ? x - 6.25 * x * x : 0.04;
    float peak = max(c.r, max(c.g, c.b));
    if (peak < start) return c;
    const float d = 1.0 - start;
    float new_peak = 1.0 - d * d / (peak + d - start);
    c *= new_peak / peak;
    float g = 1.0 - 1.0 / (desaturation * (peak - new_peak) + 1.0);
    return lerp(c, new_peak.xxx, g);
}

// JAGE's AgX form (manual 15): primaries inset towards grey, log2 over 16.5 stops, a pivoted power sigmoid, the inset undone
static const float3x3 AGX_INSET = float3x3(0.842364158, 0.078422903, 0.079212940, 0.042329808, 0.878501136, 0.079169056, 0.042377679, 0.078437347, 0.879184974);
static const float3x3 AGX_OUTSET = float3x3(1.197042268, -0.098017255, -0.099025013, -0.052904067, 1.151860517, -0.098956449, -0.052978861, -0.098039823, 1.151018684);
// source: own, manual 15 "Tonemapping"
float agx_side(float u, float p) { return u / pow(1.0 + pow(u, p), 1.0 / p); }
// source: darktable2026, own, manual 15 "Tonemapping"
public float3 agx_tonemap(float3 c) {
    const float min_ev = -12.473931188, range = 16.5, pivot_x = 10.0 / 16.5, pivot_y = 0.458656447, slope = 2.4;
    float3 x = saturate((log2(max(mul(AGX_INSET, max(c, 0.0)), 1e-10)) - min_ev) / range);
    float3 y;
    [unroll] for (int i = 0; i < 3; ++i) {
        float d = x[i] - pivot_x;
        y[i] = d >= 0.0 ? pivot_y + (1.0 - pivot_y) * agx_side(slope * d / (1.0 - pivot_y), 3.0) : pivot_y - pivot_y * agx_side(-slope * d / pivot_y, 1.5);
    }
    return saturate(mul(AGX_OUTSET, pow(y, 2.2)));
}

// Filmic: Hable's curve (manual 15); abcd is A B C D, ef_w_bias is E F W bias
// source: hable2010
float3 filmic_curve(float3 x, float4 abcd, float2 ef) { return ((x * (abcd.x * x + abcd.z * abcd.y) + abcd.w * ef.x) / (x * (abcd.x * x + abcd.y) + abcd.w * ef.y)) - ef.x / ef.y; }
// source: hable2010
public float3 filmic_tonemap(float3 x, float4 abcd, float4 ef_w_bias) {
    float3 white = filmic_curve(ef_w_bias.zzz, abcd, ef_w_bias.xy);
    return filmic_curve(max(0.0, x) * ef_w_bias.w, abcd, ef_w_bias.xy) / white;
}

// Texel to colour. The strip parameters are N, 0.5 / N^2, 0.5 / N and N / (N - 1).
// source: selan2005, own, manual 15 "Grading strip"
public float3 strip_lut_colour(float2 uv, float4 strip) {
    float across = uv.x * strip.x;
    float slice = floor(across);
    return float3(across - slice - strip.z, uv.y - strip.z, slice / strip.x) * strip.w;
}
// Lookup with texel (1 / N^2, 1 / N, N - 1). Flip strips whose green grows upwards.
// source: selan2005, own, manual 15 "Grading strip"
public float3 apply_lut_2d(uint lut, uint sampler, float3 uvw, float3 texel, bool flip_y = false) {
    float depth = uvw.b * texel.z;
    float slice = floor(depth);
    float2 at = (uvw.rg * texel.z + 0.5) * texel.xy;
    at.x += slice * texel.y;
    if (flip_y) at.y = 1.0 - at.y;
    float3 near_slice = sample_level(lut, sampler, at, 0.0).rgb;
    float3 far_slice = sample_level(lut, sampler, at + float2(texel.y, 0.0), 0.0).rgb;
    return lerp(near_slice, far_slice, depth - slice);
}

// bicubic B-spline filtering from four bilinear taps (high quality bloom)
// source: sigg2005
public float3 sample_bicubic(uint tex, uint sampler, float2 uv, float2 size) {
    float2 xy = uv * size - 0.5;
    float2 ic = floor(xy);
    float2 f = xy - ic;
    float2 w0 = (1.0 / 6.0) * (f * (f * (-f + 3.0) - 3.0) + 1.0);
    float2 w1 = (1.0 / 6.0) * (f * f * (3.0 * f - 6.0) + 4.0);
    float2 w2 = (1.0 / 6.0) * (f * (f * (-3.0 * f + 3.0) + 3.0) + 1.0);
    float2 w3 = (1.0 / 6.0) * (f * f * f);
    float2 g0 = w0 + w1, g1 = w2 + w3;
    float2 h0 = (w1 / g0) - 1.0 + ic, h1 = (w3 / g1) + 1.0 + ic;
    float2 inv = 1.0 / size;
    float3 c00 = sample_level(tex, sampler, (float2(h0.x, h0.y) + 0.5) * inv, 0.0).rgb;
    float3 c10 = sample_level(tex, sampler, (float2(h1.x, h0.y) + 0.5) * inv, 0.0).rgb;
    float3 c01 = sample_level(tex, sampler, (float2(h0.x, h1.y) + 0.5) * inv, 0.0).rgb;
    float3 c11 = sample_level(tex, sampler, (float2(h1.x, h1.y) + 0.5) * inv, 0.0).rgb;
    return g0.y * (g0.x * c00 + g1.x * c10) + g1.y * (g0.x * c01 + g1.x * c11);
}

// Interleaved gradient noise at pixel centres, with the fractional post time as the frame.
// source: wolfe2022, own, manual 15 "Post-processing volume stack"
public float gradient_noise(float2 pixel, float frame) {
    float2 p = pixel + (64.0 * 5.588238) * frac(frame / 64.0);
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}
