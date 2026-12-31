// The Weather's medium along a view ray (manual 38): Rayleigh's and the aerosol's exponential layers and the fog layer over
// flat ground at y = 0, integrated over the ray's heights. The opaques' fog, the volumetric clouds and the sky-view table share it; no globals here.
module aerial;

// the optical depth of an exponential layer of scale height h over a straight ray of length t from height y0, dir_y its vertical cosine
// source: own, manual 38 "Fog: the Weather's medium"
public float layer_depth(float y0, float dir_y, float t, float h) {
    float a = max(y0, 0.0) / h, x = dir_y * t / h;
    if (abs(x) < 1e-3) return exp(-a) * t * (1.0 - 0.5 * x);
    // the densities at both ends, never their quotient: a thin layer far below or above stays finite
    return t / x * (exp(-a) - exp(min(-(a + x), 60.0)));
}

// the ray's first t metres; air: Rayleigh's (rgb) and the aerosol's (a) extinction at sea level; layer: the fog layer's and its height
// source: hillaire2020, own, manual 38 "Fog: the Weather's medium"
public float3 aerial_transmittance(float y0, float dir_y, float t, float4 air, float2 heights, float2 layer) {
    float3 depth = air.rgb * layer_depth(y0, dir_y, t, heights.x) + air.a * layer_depth(y0, dir_y, t, heights.y);
    if (layer.x > 0.0) depth += layer.x * layer_depth(y0, dir_y, t, layer.y);
    return exp(-depth);
}

static const float kTableGround = 1.0;  // m: the sky-view table's lowest camera, whose ray to the ground is the whole one from below it too
static const float kTableRadius = 6360000.0;  // m: the round ground of that table

// the opacity of a rising ray through the layers over that ground: each layer's airmass within 2 percent from 2 degrees up
// source: dlmf, own, manual 38 "Fog: the Weather's medium"
public float3 aerial_round_opacity(float y0, float dir_y, float4 air, float2 heights, float2 layer) {
    float3 h = float3(heights, max(layer.y, 1.0));
    float3 column = 2.0 * h * exp(-max(y0, 0.0) / h) / (dir_y + sqrt(dir_y * dir_y + 3.3 / kTableRadius * h));
    return 1.0 - exp(-(air.rgb * column.x + (air.a * column.y + layer.x * column.z)));
}
// the transmittance of the whole ray as the table has it: to its round ground looking down, out through the layers over its horizon
// source: own, manual 38 "Fog: the Weather's medium"
public float3 aerial_column(float y0, float dir_y, float4 air, float2 heights, float2 layer) {
    float from = max(y0, kTableGround), over = dir_y * dir_y - 2.0 * from / kTableRadius;
    if (dir_y < 0.0 && over > 0.0) {
        // the straight line to where the ray meets the round ground
        float slope = 0.5 * (dir_y - sqrt(over));
        return aerial_transmittance(y0, slope, from / -slope, air, heights, layer);
    }
    float d = max(dir_y, 1e-4), y = max(y0, 0.0);
    float3 depth = air.rgb * (heights.x * exp(-y / heights.x)) + air.a * (heights.y * exp(-y / heights.y));
    if (layer.x > 0.0) depth += layer.x * (layer.y * exp(-y / layer.y));
    return exp(-depth / d);
}

// What a point t metres out keeps of its own light, and the opacity of the air in front of it: its in-scatter is that share of the air
// table's light, which is per opacity and so belongs to no ray's length or height.
public struct Aerial {
    public float3 transmittance;
    public float3 share;
};
// source: own, manual 38 "Fog: the Weather's medium"
public Aerial aerial(float y0, float dir_y, float t, float4 air, float2 heights, float2 layer) {
    Aerial a;
    a.transmittance = aerial_transmittance(y0, dir_y, t, air, heights, layer);
    a.share = 1.0 - a.transmittance;
    return a;
}

// The sky-view table's coordinates of a direction (Hillaire's mapping): u the azimuth from the table's sun by its square root, v the
// elevation squeezed towards the horizon, which lies `horizon` radians below 0.
public float2 sky_table_uv(float3 dir, float3 sun, float horizon) {
    // source: hillaire2020, own, manual 38 "The sky-view table on the GPU"
    float c = 1.0;
    float2 dh = dir.xz, sh = sun.xz;
    float ld = length(dh), ls = length(sh);
    if (ld > 1e-5 && ls > 1e-5) c = dot(dh, sh) / (ld * ls);
    float u = sqrt(saturate(0.5 - 0.5 * c));
    float half_pi = 1.57079632679;
    float zenith = half_pi - asin(clamp(dir.y, -1.0, 1.0));
    float horizon_zenith = half_pi - horizon;
    float v;
    if (zenith < horizon_zenith) v = (1.0 - sqrt(max(0.0, 1.0 - zenith / horizon_zenith))) * 0.5;
    else v = sqrt(saturate((zenith - horizon_zenith) / (2.0 * half_pi - horizon_zenith))) * 0.5 + 0.5;
    return float2(u, v);
}
