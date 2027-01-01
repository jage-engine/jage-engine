// The local lights in the fog (manual 15): per froxel column, what the lamps scatter towards the camera up to each slice.
import bindless;
import common;
#include "bindless_ops.slang"
#include "records_ops.slang"

[format("rgba16f")] RWTexture2D<float4> gFogOut;   // the light scattered up to a slice's far end, exposed
[format("rgba16f")] RWTexture2D<float4> gRestOut;  // the lamps at rest per froxel, the next frame's history

struct FogLightParams {
    float4x4 prev_view_projection;
    float4 prev_eye;  // xyz the last frame's camera, w what the history keeps (0 none)
    float4 range;     // x near end, y far end, z this exposure over the last frame's, w the slice jitter of this frame
    uint4 grid;       // xyz froxels, w the lamps a froxel takes
    uint4 history;    // x the last frame's gRestOut, y its sampler, z 1 while gRestOut is written
};
ConstantBuffer<FogLightParams> gParams;
StructuredBuffer<float4> gLightFog;  // per light: x Light.fog_scatter, y the least distance to the lamp in metres, z 1 at rest

static const uint kTiles = 8u;
static const float kForward = 0.5;  // the phase's asymmetry

// source: own, manual 15 "Lights in the fog"
float stored_depth(float2 at) {
    float4 c = sample_bindless_level(gCamera.local_shadows.x, gCamera.shadow_sampler, at, 0.0);
#ifdef JAGE_SHADOW_PACKED
    return dot(c.rgb, float3(16711680.0, 65280.0, 255.0)) / 16777215.0;
#else
    return c.r;
#endif
}

// one lookup in the lamp's shadow tile, its moving layer in it: 1 lit, 0 shadowed
// source: own, manual 15 "Lights in the fog"
float lamp_lit(LightData light, float3 position, float3 l) {
    if (gCamera.shadow_params.w < 0.5 || light.spot.w < 0.5) return 1.0;
    uint entry = uint(light.spot.w) - 1u;
    if (light.direction_type.w < 1.5) {
        float3 d = position - light.position_range.xyz, a = abs(d);
        entry += (a.x >= a.y && a.x >= a.z) ? (d.x > 0.0 ? 0u : 1u) : (a.y >= a.z ? (d.y > 0.0 ? 2u : 3u) : (d.z > 0.0 ? 4u : 5u));
    }
    ShadowData sd = shadow_record(entry);
    float3 rel = position - sd.sphere.xyz;
    float4 clip = mul(sd.view_projection, float4(rel + l * (sd.params.x * max(dot(rel, sd.forward.xyz), 0.05)), 1.0));
    if (clip.w <= 0.0) return 1.0;
    float3 ndc = clip.xyz / clip.w;
    float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    if (any(uv < 0.0) || any(uv > 1.0) || ndc.z > 1.0) return 1.0;
    float side = float(gCamera.local_shadows.y), half_texel = 0.5 / side;
    float2 at = clamp(uv * sd.rect.z, half_texel, sd.rect.z - half_texel);
    float stored = stored_depth(sd.rect.xy + at);
    if (sd.sphere.w > 0.5) {
        uint code = uint(sd.sphere.w + 0.5) - 1u;
        stored = min(stored, stored_depth(float2(float(code % 1024u), float(code / 1024u)) * 16.0 / side + at));
    }
    return ndc.z <= stored ? 1.0 : 1.0 - sd.forward.w;
}

// Ray through a projected point (source: own, manual 15 "Lights in the fog")
float3 view_ray(float2 clip) {
    float4x4 p = gCamera.projection;
    float3 ahead = float3((clip.x + p[0][2]) / p[0][0], (clip.y + p[1][2]) / p[1][1], -1.0);
    return normalize(mul(ahead, (float3x3)gCamera.view));
}

// what the fog leaves of the light over the ray's first t metres
// source: own, manual 15 "Lights in the fog"
float fog_kept(float3 dir, float t, float view_depth) {
    if (gCamera.fog_mode == 4u) {
        float air = aerial_transmittance(camera_altitude(), dir.y, t, gCamera.fog_air, gCamera.fog_heights.xy, gCamera.fog_layer.xy).g;
        return min(air * exp(-camera_zone_fog(dir, t)), 1.0);
    }
    float3 colour;
    float visible;
    environment_fog_terms(view_depth, gCamera.position.xyz + dir * t, colour, visible);
    return visible;
}

// a cone's edge narrower than a froxel, softened over three froxels, as a bilinear read needs and dimmed by the area it gains, so it does not step from froxel to froxel
// source: own, manual 15 "Lights in the fog"
float widen_cone(inout LightData light, float froxel_tan) {
    float c = light.spot.x;
    if (c <= 0.1) return 1.0;
    float outer = sqrt(max(1.0 / (c * c) - 1.0, 0.0)), inner = sqrt(max(1.0 / (light.spot.y * light.spot.y) - 1.0, 0.0));
    float pad = max(froxel_tan - 0.5 * (outer - inner), 0.0), wide = outer + pad, core = max(inner - pad, 0.0);
    light.spot.x = 1.0 / sqrt(1.0 + wide * wide);
    light.spot.y = 1.0 / sqrt(1.0 + core * core);
    return (outer * outer + inner * inner) / (wide * wide + core * core);
}

// the part of the ray's a to b inside a spot's cone; false: none of it
// Ray and cone quadratic (source: own, manual 15 "Lights in the fog")
bool cone_part(LightData light, float3 eye, float3 dir, inout float a, inout float b) {
    float c = light.spot.x;
    if (c <= 0.0) return true;
    float3 w = eye - light.position_range.xyz, axis = light.direction_type.xyz;
    float dv = dot(dir, axis), wv = dot(w, axis), c2 = c * c;
    float qa = dv * dv - c2, qb = dv * wv - c2 * dot(dir, w), root = qb * qb - qa * (wv * wv - c2 * dot(w, w));
    if (abs(qa) < 1e-6) return true;
    if (root <= 0.0) return qa > 0.0;
    root = sqrt(root);
    float r0 = (-qb - root) / qa, r1 = (-qb + root) / qa, low = min(r0, r1), high = max(r0, r1);
    if (qa < 0.0) {
        if (wv + dv * 0.5 * (low + high) <= 0.0) return false;
        a = max(a, low);
        b = min(b, high);
    } else if (dv > 0.0) a = max(a, high);
    else b = min(b, low);
    return b > a;
}

// the lamp's range and cone falloff without the distance's, its mean over the ray's a to b at three Gauss points
// source: weisstein2026, own, manual 15 "Lights in the fog"
float edge_mean(LightData light, float3 eye, float3 dir, float a, float b) {
    float sum = 0.0;
    for (int i = -1; i <= 1; ++i) {
        float3 at = eye + dir * lerp(a, b, 0.5 + 0.3872983 * float(i));
        float3 d = light.position_range.xyz - at;
        float d2 = max(dot(d, d), 1e-4);
        float kept = punctual_attenuation(light, d / sqrt(d2), d2) * d2 * (i == 0 ? 0.4444444 : 0.2777778);
        if (kept > 0.0) kept *= light_function(light, d / sqrt(d2), at);
        sum += kept;
    }
    return sum;
}

// the lamps at rest of the last frame at a point; w 0 where that frame's volume did not hold it
// source: own, manual 15 "Lights in the fog"
float4 last_rest(float3 p) {
    float4 clip = mul(gParams.prev_view_projection, float4(p, 1.0));
    if (clip.w <= 1e-4) return float4(0.0, 0.0, 0.0, 0.0);
    float2 uv = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
    float t = length(p - gParams.prev_eye.xyz);
    if (any(uv < 0.0) || any(uv > 1.0) || t <= gParams.range.x || t >= gParams.range.y) return float4(0.0, 0.0, 0.0, 0.0);
    float slices = float(gParams.grid.z);
    float s = clamp(log(t / gParams.range.x) / log(gParams.range.y / gParams.range.x) * slices - 0.5, 0.0, slices - 1.0);
    uint k0 = uint(s), k1 = min(k0 + 1u, gParams.grid.z - 1u);
    float2 size = float2(gParams.grid.xy), inner = clamp(uv * size, float2(0.5, 0.5), size - 0.5);
    float2 atlas = size * float2(float(kTiles), float((gParams.grid.z + kTiles - 1u) / kTiles));
    float3 a = sample_bindless_level(gParams.history.x, gParams.history.y, (float2(float(k0 % kTiles), float(k0 / kTiles)) * size + inner) / atlas, 0.0).rgb;
    float3 b = sample_bindless_level(gParams.history.x, gParams.history.y, (float2(float(k1 % kTiles), float(k1 / kTiles)) * size + inner) / atlas, 0.0).rgb;
    return float4(lerp(a, b, s - float(k0)), 1.0);
}

// source: jimenez2014, henyey1941, own, manual 15 "Lights in the fog"
[shader("compute")]
[numthreads(8, 8, 1)]
void csFogLights(uint3 id : SV_DispatchThreadID) {
    uint2 size = gParams.grid.xy;
    if (any(id.xy >= size)) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(size), pixel = uv * gCamera.viewport.xy;
    float3 dir = view_ray(float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0)), eye = gCamera.position.xyz;
    float ahead = -mul((float3x3)gCamera.view, dir).z;
    float jitter = frac(52.9829189 * frac(dot(float2(id.xy) + 0.5, float2(0.06711056, 0.00583715))) + gParams.range.w);
    float across = 2.0 / (abs(gCamera.projection[1][1]) * float(size.y));  // a froxel's height at one metre
    float ratio = pow(gParams.range.y / gParams.range.x, 1.0 / float(gParams.grid.z));
    float t0 = gParams.range.x, before = -1.0;  // below 0: not asked yet
    float3 sum = float3(0.0, 0.0, 0.0);
    for (uint k = 0u; k < gParams.grid.z; ++k) {
        float t1 = t0 * ratio, middle = 0.5 * (t0 + t1);
        float3 rest = float3(0.0, 0.0, 0.0), moving = float3(0.0, 0.0, 0.0);
        uint base = cluster_index(pixel, middle * ahead) * kClusterStride, count = cluster_light_count(base), lit = 0u;
        bool reached = false;
        float after = -1.0, lost = 0.0;
        if (count > 0u) {
            if (before < 0.0) before = fog_kept(dir, t0, t0 * ahead);
            after = fog_kept(dir, t1, t1 * ahead);
            lost = max(before - after, 0.0);
        }
        for (uint i = 0u; i < count && lit < gParams.grid.w; ++i) {
            uint index = cluster_light_at(base + 1u + i);
            LightData light = light_record(index);
            if (light.direction_type.w < 0.5 || light.spot.w < -0.5) continue;
            float4 fog = gLightFog[index];
            if (fog.x <= 0.0) continue;
            bool still = fog.z > 0.5;
            // the part of the slice inside the lamp's range, and the falloff's mean over it: a lamp smaller than a slice keeps its light
            float3 to_lamp = light.position_range.xyz - eye;
            float closest = dot(to_lamp, dir), off2 = max(dot(to_lamp, to_lamp) - closest * closest, 0.0);
            float half2 = light.position_range.w * light.position_range.w - off2;
            if (half2 <= 0.0) continue;
            float chord = sqrt(half2), a = max(t0, closest - chord), b = min(t1, closest + chord);
            if (b <= a) continue;
            float froxel = 0.5 * middle * across, away = clamp(closest, a, b) - closest, wide = 1.0;
            if (light.direction_type.w > 1.5) {
                wide = widen_cone(light, 3.0 * froxel / max(sqrt(off2 + away * away), froxel));
                if (!cone_part(light, eye, dir, a, b)) continue;
            }
            float h = max(sqrt(off2), max(fog.y, froxel));
            float strength = wide * (atan((b - closest) / h) - atan((a - closest) / h)) / (h * (t1 - t0)) * edge_mean(light, eye, dir, a, b);
            if (strength <= 0.0) continue;
            ++lit;
            reached = reached || still;
            float3 p = eye + dir * lerp(a, b, still ? jitter : 0.5), l = normalize(light.position_range.xyz - p);
            // Henyey-Greenstein times pi, as the surfaces' albedo stands for the reflected share over pi
            float phase = 0.25 * (1.0 - kForward * kForward) / pow(1.0 + kForward * kForward - 2.0 * kForward * dot(l, dir), 1.5);
            float3 light_in = light.color_intensity.rgb * (light.color_intensity.w * strength * phase * fog.x * lamp_lit(light, p, l));
            if (still) rest += light_in; else moving += light_in;
        }
        rest = min(light_within(rest * gCamera.position.w, kMostLight), kMostLight);
        if (reached && gParams.prev_eye.w > 0.0) {
            float4 then = last_rest(eye + dir * middle);
            rest = lerp(rest, min(light_within(then.rgb * gParams.range.z, kMostLight), kMostLight), then.w * gParams.prev_eye.w);
        }
        uint2 at = uint2(k % kTiles, k / kTiles) * size + id.xy;
        if (gParams.history.z != 0u) gRestOut[at] = float4(rest, 1.0);
        // the last quarter of the reach fades the lamps out
        sum += (rest + moving * gCamera.position.w) * (lost * saturate(4.0 - 4.0 * middle / gParams.range.y));
        gFogOut[at] = float4(min(light_within(sum, kMostLight), kMostLight), 1.0);
        before = after;
        t0 = t1;
    }
}
