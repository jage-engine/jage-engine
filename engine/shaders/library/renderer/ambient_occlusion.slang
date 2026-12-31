// Ground truth ambient occlusion (Jimenez et al. 2016, "Practical Real-Time Strategies for Accurate Indirect Occlusion"); manual 15, "Ambient occlusion".
import bindless;
import post_common;
import depth_pyramid;
import octahedral;
import records;
#include "bindless_ops.slang"

struct AOParams {
    float4 top_left, x_extent, y_extent, z_extent;  // camera-relative near-plane frame in world orientation
    float4 right, down;     // the image plane's unit axes in world orientation
    float4 proj;            // x 1 / near, y 1 / far, z orthographic, w far
    float4 target;          // the occlusion target: width, height, 1 / width, 1 / height
    float4 source;          // the prepass: width, height, 1 / width, 1 / height
    float4 ao;              // radius in metres, falloff share, prepass pixels per metre at depth 1, the largest radius in pixels
    float4 shape;           // intensity, max distance, prepass pixels per target texel, steps per side
    float4 noise;           // slice rotation and step offset of this frame, slices, 0
    float4 prev_row0, prev_row1, prev_row3;  // last frame's clip x, y, w of a camera-relative position (perspective)
    float4 temporal;        // blend weight of the new frame, depth tolerance, history valid, 0
    DepthPyramidInfo pyramid;
};
ConstantBuffer<AOParams> gParams;
#ifndef JAGE_PYRAMID_TEXTURE
#if JAGE_RECORD_TEXTURES
[vk::binding(7, 2)] StructuredBuffer<float> gDepthPyramid;
#define pyramid_at(i) asfloat(record_load(7u, (i) * 4u))
#else
StructuredBuffer<float> gDepthPyramid;
#define pyramid_at(i) gDepthPyramid[i]
#endif
#endif
struct AOPush { uint depth; uint normals; uint input; uint history; uint point_sampler; uint linear_sampler; uint pyramid; uint pad1; };
ConstantBuffer<AOPush> gPush;

static const float PI = 3.14159265;
static const float HALF_PI = 1.57079633;

// source: own, manual 15 "Ambient occlusion"
[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

// source: own, manual 15 "Ambient occlusion"
bool orthographic() { return gParams.proj.z > 0.5; }
// source: own, manual 15 "Ambient occlusion"
bool is_sky(float eye) { return eye >= gParams.proj.w * 0.9999; }
// the depth a relative tolerance scales with: the eye depth, or the view's height in an orthographic view
// source: own, manual 15 "Ambient occlusion"
float depth_scale(float eye) { return orthographic() ? length(gParams.y_extent.xyz) : eye; }

// camera-relative position in world orientation at a prepass uv and linear eye depth
// View ray geometry (source: own, manual 15 "Ambient occlusion")
float3 view_position(float2 uv, float eye) {
    float3 on_plane = gParams.top_left.xyz + uv.x * gParams.x_extent.xyz + uv.y * gParams.y_extent.xyz;
    if (orthographic()) return on_plane + gParams.z_extent.xyz * (eye * gParams.proj.y);
    return on_plane * (eye * gParams.proj.x);
}
// View ray geometry (source: own, manual 15 "Ambient occlusion")
float3 view_direction(float3 p) {
    if (orthographic()) return -normalize(gParams.z_extent.xyz);
    return -normalize(p);
}

// source: own, manual 15 "Ambient occlusion"
int2 source_size() { return int2(gParams.source.xy); }
// source: own, manual 15 "Ambient occlusion"
float prepass_depth(int2 p) { return bindless_load(gPush.depth, int3(clamp(p, int2(0, 0), source_size() - 1), 0)).r; }
// source: own, manual 15 "Ambient occlusion"
float3 prepass_normal(int2 p) { return bindless_load(gPush.normals, int3(clamp(p, int2(0, 0), source_size() - 1), 0)).xyz; }
// Reads (min, max) depth at (level, cell) from either the compute storage buffer or the fragment mip-chain texture.
// source: own, manual 15 "Ambient occlusion"
float2 pyramid_load(uint level, int2 cell) {
#ifdef JAGE_PYRAMID_TEXTURE
    int2 size = int2(pyramid_size(gParams.pyramid, level));
    int2 c = clamp(cell, int2(0, 0), max(size - 1, int2(0, 0)));
    float d = bindless_load(gPush.pyramid, int3(c, int(level))).r;
    return float2(d, d);
#else
    uint2 c = uint2(cell);
    return float2(pyramid_at(pyramid_min_index(gParams.pyramid, level, c)), pyramid_at(pyramid_max_index(gParams.pyramid, level, c)));
#endif
}

// a cell's depth at a pyramid level: the prepass texel at level 0; above, midway between min and max on one surface, else the nearest
// source: own, manual 15 "Ambient occlusion"
float cell_depth(uint level, int2 cell) {
    if (level == 0u) return prepass_depth(cell);
    float2 lh = pyramid_load(level, cell);
    float lo = lh.x, hi = lh.y;
    return is_sky(hi) || hi - lo > 0.05 * depth_scale(lo) ? lo : 0.5 * (lo + hi);
}
// a horizon sample at `at`: at level 0 the four texels around it in one gather, 1/z (z when orthographic) interpolated where they lie
// on one surface (exact on a plane), else the nearest texel at its centre; above, the nearest cell at its centre
float sample_depth(uint level, float2 at, out float2 where) {
    // source: own, manual 15 "Ambient occlusion"
    if (level > 0u) {
        float scale = float(1u << level);
        int2 size = int2(pyramid_size(gParams.pyramid, level));
        int2 cell = clamp(int2(floor(at / scale)), int2(0, 0), size - 1);
        where = min((float2(cell) + 0.5) * scale, float2(source_size()));
        return cell_depth(level, cell);
    }
    float2 g = at - 0.5;
    float2 base = floor(g);
    float2 f = g - base;
    float4 z = bindless_gather_red(gPush.depth, gPush.point_sampler, (base + 1.0) * gParams.source.zw);
    float z00 = z.w, z10 = z.z, z01 = z.x, z11 = z.y;
    float lo = min(min(z00, z10), min(z01, z11)), hi = max(max(z00, z10), max(z01, z11));
    if (is_sky(hi) || hi - lo > 0.05 * depth_scale(lo)) {
        int2 cell = clamp(int2(floor(at)), int2(0, 0), source_size() - 1);
        where = float2(cell) + 0.5;
        float2 pick = step(0.5, f);
        return lerp(lerp(z00, z10, pick.x), lerp(z01, z11, pick.x), pick.y);
    }
    where = at;
    if (orthographic()) return lerp(lerp(z00, z10, f.x), lerp(z01, z11, f.x), f.y);
    return 1.0 / lerp(lerp(1.0 / z00, 1.0 / z10, f.x), lerp(1.0 / z01, 1.0 / z11, f.x), f.y);
}

// the prepass pixel an occlusion texel stands for: the top-left one of its block
// Scale pixel by block width (source: own, manual 15 "Ambient occlusion")
int2 source_pixel(int2 t) { return t * int(gParams.shape.z); }

// interleaved gradient noise (Jimenez 2014)
// source: jimenez2014
float gradient_noise(float2 pixel) { return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715)))); }

// The slice integrals of the visibility and of the bent normal between the horizon angles h0 <= 0 <= h1 around the projected normal's angle n.
// source: jimenez2016
float visibility_term(float h, float n) { return 0.25 * (cos(n) - cos(2.0 * h - n) + 2.0 * h * sin(n)); }
// source: jimenez2016
float bent_sin_term(float h, float n) { float s = sin(h), c = cos(h); return cos(n) * s * s * s / 3.0 + sin(n) * (c * c * c / 3.0 - c); }
// source: jimenez2016
float bent_cos_term(float h, float n) { float s = sin(h), c = cos(h); return -cos(n) * c * c * c / 3.0 + sin(n) * s * s * s / 3.0; }

// the eye depth over the far plane, for the history's disocclusion test (the filters read the prepass depth itself)
// source: own, manual 15 "Ambient occlusion"
float4 pack_occlusion(float3 bent, float visibility, float eye) {
#ifdef JAGE_AO_WORK
    return float4(is_sky(eye) ? 1.0 : 0.0, eye - gParams.shape.y, visibility, 1.0);
#else
    return float4(octahedral_encode(bent), visibility, eye * gParams.proj.y);
#endif
}
// Depth times far distance (source: own, manual 15 "Ambient occlusion")
float texel_eye(float4 t) { return t.w * gParams.proj.w; }
// source: own, manual 15 "Ambient occlusion"
float3 unpack_bent(float4 t) { return octahedral_decode(t.xy); }

// the horizon search at prepass pixel p: oct bent normal, visibility, eye depth; `turn` rotates the slices and offsets the steps
// source: jimenez2016, own, manual 15 "Ambient occlusion"
float4 horizon(int2 p, float2 noise_at, float2 turn, float eye, float3 n) {
    if (dot(n, n) < 0.25) return pack_occlusion(float3(0.0, 1.0, 0.0), 1.0, eye);
    n = normalize(n);
    float2 centre = float2(p) + 0.5;
    float3 pos = view_position(centre * gParams.source.zw, eye);
    float3 v = view_direction(pos);
    float radius = gParams.ao.x;
    float pixels = gParams.ao.z * radius / (orthographic() ? 1.0 : eye);
    pixels = min(pixels, gParams.ao.w);
    if (pixels < 1.0) return pack_occlusion(n, 1.0, eye);
    if (eye >= gParams.shape.y) return pack_occlusion(normalize(n), 1.0, eye);  // the final normalization at zero fade
#ifdef JAGE_AO_WORK
    return pack_occlusion(n, 0.0, eye);  // visibility zero marks entry into the search
#else
    uint slices = min(uint(gParams.noise.z), 8u), steps = min(uint(gParams.shape.w), 32u);
    float rotation = frac(gradient_noise(noise_at) + turn.x);
    float jitter = frac(gradient_noise(float2(-noise_at.y, noise_at.x)) + turn.y);
    float falloff_from = radius * (1.0 - gParams.ao.y);
    float falloff_scale = 1.0 / max(radius - falloff_from, 1e-4);
    uint levels = pyramid_levels(gParams.pyramid);
    float visibility = 0.0, open = 0.0;
    float3 bent = float3(0.0, 0.0, 0.0);
    for (uint s = 0u; s < slices; ++s) {
        float phi = (float(s) + rotation) * PI / float(slices);
        float2 d = float2(cos(phi), sin(phi));
        float3 dir = gParams.right.xyz * d.x + gParams.down.xyz * d.y;
        float3 o = normalize(dir - dot(dir, v) * v);
        float3 axis = cross(v, o);
        float3 projected = n - axis * dot(n, axis);
        float projected_length = length(projected);
        if (projected_length < 1e-4) continue;
        float inv_projected_length = 1.0 / projected_length;
        float cos_n = clamp(dot(projected, v) * inv_projected_length, -1.0, 1.0);
        float angle_n = (dot(projected, o) < 0.0 ? -1.0 : 1.0) * acos(cos_n);
        // each side starts at the tangent plane, and a fading sample lerps from there, never from behind it
        float low0 = cos(angle_n + HALF_PI), low1 = cos(angle_n - HALF_PI);
        float horizon0 = low0, horizon1 = low1;
        for (uint side = 0u; side < 2u; ++side) {
            float toward = side == 0u ? 1.0 : -1.0;
            float low = side == 0u ? low0 : low1, low_sin = cos_n;  // negative where the normal turns from the view
            bool past = toward * angle_n > 0.0;  // the normal leans to this side: a sample can stand beyond it
            float horizon = low;
            for (uint k = 0u; k < steps; ++k) {
                float f = (float(k) + jitter) / float(steps);
                float distance = 1.0 + f * f * (pixels - 1.0);
                float2 at = centre + toward * d * distance;
                int2 q = int2(floor(at));
                if (any(q < int2(0, 0)) || any(q >= source_size())) break;
                // Distance is at least one pixel. Its exponent gives the integer log directly.
                uint level = min(uint(max(int(asuint(distance) >> 23u) - 131, 0)), levels - 1u);
                float2 sample_centre;
                float z = sample_depth(level, at, sample_centre);
                if (is_sky(z)) continue;
                float3 delta = view_position(sample_centre * gParams.source.zw, z) - pos;
                float len2 = dot(delta, delta);
                if (len2 < 1e-10) continue;
                float inv_len = rsqrt(len2);
                float c = dot(delta, v) * inv_len;
                // a texel's centre lies beside the slice: its height over the tangent plane counts, not its angle to the view
                float up = clamp(dot(delta, n) * inv_len * inv_projected_length, -1.0, 1.0);
                if (!past || c < cos_n) c = low * sqrt(1.0 - up * up) + low_sin * up;
                float weight = saturate((radius - len2 * inv_len) * falloff_scale);
                horizon = max(horizon, lerp(low, c, weight));
            }
            if (side == 0u) horizon0 = horizon;
            else horizon1 = horizon;
        }
        float h1 = acos(clamp(horizon0, -1.0, 1.0));
        float h0 = -acos(clamp(horizon1, -1.0, 1.0));
        h0 = angle_n + max(h0 - angle_n, -HALF_PI);
        h1 = angle_n + min(h1 - angle_n, HALF_PI);
        visibility += projected_length * (visibility_term(h0, angle_n) + visibility_term(h1, angle_n));
        open += projected_length * (cos(angle_n) + angle_n * sin(angle_n));
        float gs = bent_sin_term(h1, angle_n) + bent_sin_term(h0, angle_n) - 2.0 * bent_sin_term(0.0, angle_n);
        float gc = bent_cos_term(h1, angle_n) + bent_cos_term(h0, angle_n) - 2.0 * bent_cos_term(0.0, angle_n);
        bent += projected_length * (gs * o + gc * v);
    }
    // over the slices' unoccluded integrals: exactly 1 on open ground, so a clamp never biases the sum (ratio estimator)
    visibility = open > 1e-6 ? saturate(visibility / open) : 1.0;
    float3 b = dot(bent, bent) > 1e-12 ? normalize(bent) : n;
    visibility = pow(max(visibility, 1e-6), gParams.shape.x);
    float fade = saturate((gParams.shape.y - eye) / max(0.1 * gParams.shape.y, 1e-3));
    visibility = lerp(1.0, visibility, fade);
    b = normalize(lerp(n, b, fade * min(gParams.shape.x, 1.0)));  // the bend weakens with the intensity below 1 as the visibility does
    return pack_occlusion(b, visibility, eye);
#endif
}

// source: own, manual 15 "Ambient occlusion"
[shader("fragment")]
float4 fsHorizon(FullscreenOut i) : SV_Target {
    int2 t = int2(i.position.xy);
    int2 p = source_pixel(t);
    float eye = prepass_depth(p);
    if (is_sky(eye)) return pack_occlusion(float3(0.0, 1.0, 0.0), 1.0, eye);
    return horizon(p, float2(t), gParams.noise.xy, eye, prepass_normal(p));
}

// the edge-aware weight of a neighbour: its distance from the centre's tangent plane relative to the depth, and its normal
// source: own, manual 15 "Ambient occlusion"
float neighbour_weight(float3 centre_pos, float3 centre_n, float centre_eye, int2 q, float4 texel) {
    int2 p = source_pixel(q);
    float texel_depth = prepass_depth(p);
    if (is_sky(texel_depth)) return 0.0;
    float3 pos = view_position((float2(p) + 0.5) * gParams.source.zw, texel_depth);
    float scale = max(depth_scale(centre_eye), 1e-3);
    float plane = abs(dot(pos - centre_pos, centre_n)) / scale;
    float3 nq = prepass_normal(p);
    float facing = saturate(dot(normalize(nq + 1e-6), centre_n));
    facing *= facing; facing *= facing;
    return saturate(1.0 - plane * 40.0) * facing;
}

// source: own, manual 15 "Ambient occlusion"
float4 spatial(FullscreenOut i, int2 axis) {
    int2 t = int2(i.position.xy);
    BindlessTexture2D input = bindless_texture_ref(gPush.input);
    int2 size = int2(gParams.target.xy);
    float4 c = input.Load(int3(t, 0));
    int2 p = source_pixel(t);
    float eye = prepass_depth(p);
    if (is_sky(eye)) return c;
    float3 n = normalize(prepass_normal(p) + 1e-6);
    float3 pos = view_position((float2(p) + 0.5) * gParams.source.zw, eye);
    float total = 1.0, visibility = c.z;
    float3 bent = unpack_bent(c);
    for (int k = -2; k <= 2; ++k) {
        if (k == 0) continue;
        int2 q = clamp(t + axis * k, int2(0, 0), size - 1);
        float4 s = input.Load(int3(q, 0));
        float w = neighbour_weight(pos, n, eye, q, s) * (abs(k) == 1 ? 1.0 : 0.6);
        visibility += s.z * w;
        bent += unpack_bent(s) * w;
        total += w;
    }
    return pack_occlusion(normalize(bent), visibility / total, eye);
}

// source: own, manual 15 "Ambient occlusion"
[shader("fragment")]
float4 fsSpatialH(FullscreenOut i) : SV_Target { return spatial(i, int2(1, 0)); }
// source: own, manual 15 "Ambient occlusion"
[shader("fragment")]
float4 fsSpatialV(FullscreenOut i) : SV_Target { return spatial(i, int2(0, 1)); }

static const int kStepReach = 5;        // texels between the compared ones: no tap of the spatial filter in common
static const float kStepFloor = 0.004;  // a mean step in visibility below it is none
static const float kStepRange = 0.02;   // beyond the floor and chance: the new frame alone
static const float kTurnFloor = 0.02;   // the same for the bent normal
static const float kTurnRange = 0.1;
static const float kDepthStep = 6e-8;   // the coarsest step of the stored depth, a half float over the far plane
static const float kSameFace = 0.85;    // the cosine below which a held bent normal is another face's

// neither the camera nor a surface moved at texel q: it and the four beside it hold the depths of the frame before
// source: own, manual 15 "Ambient occlusion"
bool stood_still(BindlessTexture2D input, BindlessTexture2D history, int2 q, int2 last) {
    for (int k = 0; k < 5; ++k) {
        int2 at = clamp(q + int2((k == 1 ? 1 : 0) - (k == 2 ? 1 : 0), (k == 3 ? 1 : 0) - (k == 4 ? 1 : 0)), int2(0, 0), last);
        if (input.Load(int3(at, 0)).w != history.Load(int3(at, 0)).w) return false;
    }
    return true;
}

// the new frame over the reprojected history: a tenth where the two differ by chance, all of it where they differ alike all around
// source: own, manual 15 "Ambient occlusion"
[shader("fragment")]
float4 fsTemporal(FullscreenOut i) : SV_Target {
    int2 t = int2(i.position.xy);
    BindlessTexture2D input = bindless_texture_ref(gPush.input), history = bindless_texture_ref(gPush.history);
    int2 last = int2(gParams.target.xy) - 1, p = source_pixel(t);
    float4 c = input.Load(int3(t, 0));
    float eye = prepass_depth(p);
    if (is_sky(eye) || gParams.temporal.z < 0.5) return c;
    float3 pos = view_position((float2(p) + 0.5) * gParams.source.zw, eye), n = normalize(prepass_normal(p) + 1e-6);
    float there = dot(gParams.prev_row3, float4(pos, 1.0));
    if (there <= 1e-4) return c;
    float2 ndc = float2(dot(gParams.prev_row0, float4(pos, 1.0)), dot(gParams.prev_row1, float4(pos, 1.0))) / there;
    float2 uv = float2(0.5 + 0.5 * ndc.x, 0.5 - 0.5 * ndc.y);
    if (any(uv < float2(0.0, 0.0)) || any(uv >= float2(1.0, 1.0))) return c;
    // the held value: the four texels around the place, those of this surface's plane
    float2 at = (uv * gParams.source.xy - 0.5) / gParams.shape.z, f = frac(at);
    float tolerance = gParams.temporal.y, rounding = kDepthStep * gParams.proj.w, facing = dot(n, pos), held = 0.0, old = 0.0;
    float3 before = float3(0.0, 0.0, 0.0), now = unpack_bent(c);
    for (int k = 0; k < 4; ++k) {
        int2 o = int2(k & 1, k >> 1), q = int2(floor(at)) + o, place = clamp(q, int2(0, 0), last);
        float4 h = history.Load(int3(place, 0));
        float3 bent = unpack_bent(h);
        // the first row of a cube's top lies near the plane of its side: once the cube has moved on, it is no history of the side
        if (dot(bent, now) < kSameFace && !stood_still(input, history, place, last)) continue;
        float3 ray = view_position((float2(p) + 0.5 + (float2(q) - at) * gParams.shape.z) * gParams.source.zw, eye);
        float expected = there * clamp(facing / min(dot(n, ray), -1e-4), 0.8, 1.25);
        float w = saturate(1.0 - abs(texel_eye(h) - expected) / (tolerance * expected + rounding)) * (o.x == 0 ? 1.0 - f.x : f.x) * (o.y == 0 ? 1.0 - f.y : f.y);
        old += w * h.z;
        before += w * bent;
        held += w;
    }
    if (held < 0.05) return c;
    // the mean step from held to new over this surface's texels around, against how far their scatter alone moves such a mean
    float count = 0.0, step1 = 0.0, step2 = 0.0, turn2 = 0.0;
    float3 turn1 = float3(0.0, 0.0, 0.0);
    for (int y = -1; y <= 1; ++y) for (int x = -1; x <= 1; ++x) {
        int2 q = clamp(t + kStepReach * int2(x, y), int2(0, 0), last);
        float4 v = input.Load(int3(q, 0)), h = bindless_sample_level(gPush.history, gPush.linear_sampler, (at + float2(q - t) + 0.5) * gParams.target.zw, 0.0);
        float ve = texel_eye(v);
        if (abs(dot(n, view_position((float2(source_pixel(q)) + 0.5) * gParams.source.zw, ve) - pos)) > tolerance * eye + rounding) continue;
        if (abs(texel_eye(h) * eye - ve * there) > (1.5 * tolerance * ve + 2.0 * rounding) * there) continue;
        float d = v.z - h.z;
        float3 b = unpack_bent(v) - unpack_bent(h);
        step1 += d; step2 += d * d;
        turn1 += b; turn2 += dot(b, b);
        count += 1.0;
    }
    float share = 0.0;
    if (count > 2.5) {
        step1 /= count; turn1 /= count;
        float margin = 12.0 / (count - 1.0) / sqrt(count - 1.0);  // 1.5 standard errors over nine texels, 3 over five: few say little
        float chance = margin * sqrt(max(step2 / count - step1 * step1, 0.0)), chance_turn = margin * sqrt(max(turn2 / count - dot(turn1, turn1), 0.0));
        share = saturate(max((abs(step1) - chance - kStepFloor) / kStepRange, (length(turn1) - chance_turn - kTurnFloor) / kTurnRange));
    }
    // within the new values right beside it: a surface laid bare keeps nothing of what covered it
    float2 range = float2(c.z, c.z);
    for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) {
        float v = input.Load(int3(clamp(t + int2(i, j), int2(0, 0), last), 0)).z;
        range = float2(min(range.x, v), max(range.y, v));
    }
    float a = lerp(gParams.temporal.x, 1.0, share);
    return pack_occlusion(normalize(lerp(normalize(before + 1e-6), now, a) + 1e-6), lerp(clamp(old / held, range.x - 0.02, range.y + 0.02), c.z, a), eye);
}

// the half-resolution result at prepass resolution: the four nearest texels by their bilinear weight, their depth and their normal
// source: own, manual 15 "Ambient occlusion"
[shader("fragment")]
float4 fsUpsample(FullscreenOut i) : SV_Target {
    int2 p = int2(i.position.xy);
    float eye = prepass_depth(p);
    if (is_sky(eye)) return pack_occlusion(float3(0.0, 1.0, 0.0), 1.0, eye);
    float3 normal = prepass_normal(p);
    float3 n = normalize(normal + 1e-6);
    float3 pos = view_position((float2(p) + 0.5) * gParams.source.zw, eye);
    BindlessTexture2D input = bindless_texture_ref(gPush.input);
    int2 size = int2(gParams.target.xy);
    float2 at = float2(p) / gParams.shape.z;
    int2 base = int2(floor(at));
    float2 f = at - float2(base);
    float total = 0.0, visibility = 0.0;
    float3 bent = float3(0.0, 0.0, 0.0);
    for (int y = 0; y <= 1; ++y) for (int x = 0; x <= 1; ++x) {
        int2 q = clamp(base + int2(x, y), int2(0, 0), size - 1);
        float4 s = input.Load(int3(q, 0));
        float w = neighbour_weight(pos, n, eye, q, s);
        w *= (x == 0 ? 1.0 - f.x : f.x) * (y == 0 ? 1.0 - f.y : f.y);
        visibility += s.z * w;
        bent += unpack_bent(s) * w;
        total += w;
    }
    if (total < 1e-4) return horizon(p, float2(p), float2(0.0, 0.0), eye, normal);  // no neighbour on this surface: its own search, the noise at rest
    return pack_occlusion(normalize(bent), visibility / total, eye);
}
