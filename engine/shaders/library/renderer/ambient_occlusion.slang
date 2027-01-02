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
    float intensity, max_distance, divider;
    uint steps;
    float2 noise;           // rotation, step offset
    uint slices;
    float thickness;        // metres at 3 m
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
int2 source_pixel(int2 t) { return t * int(gParams.divider); }

// interleaved gradient noise (Jimenez 2014)
// source: jimenez2014
float gradient_noise(float2 pixel) { return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715)))); }

// A quarter turn spans 16 sectors. Fold at 45 degrees before approximating atan.
// source: own, manual 15 "Ambient occlusion"
float sector(float up, float tangent) {
    float x = abs(tangent);
    float r = min(up, x) / max(max(up, x), 1e-9);
    float a = r * (8.0 + 2.78 * (1.0 - r));
    if (x < up) a = 16.0 - a;
    return tangent < 0.0 ? a : 32.0 - a;
}

// The half-open interval of sector centres, with no shift by 32 even at the ends.
// source: visibility-mask2023, own, manual 15 "Ambient occlusion"
uint covered_sectors(float a, float b) {
    uint first = uint(clamp(min(a, b) + 0.5, 0.0, 32.0));
    uint end = uint(clamp(max(a, b) + 0.5, 0.0, 32.0));
    uint bits = (0xffffffffu << (first & 31u)) & (0xffffffffu >> ((32u - end) & 31u));
    return first < end ? bits : 0u;
}

// Weight four sectors at a time by the cosine and the spherical area at their common midpoint.
// source: own, manual 15 "Ambient occlusion"
float4 free_counts(uint bits) {
#if JAGE_RECORD_TEXTURES && !JAGE_SLOT_INDEXED
    // GLSL ES 3.00 has no bitCount. Sum pairs, then groups of four in the low half.
    uint pairs = (bits & 0x5555u) + ((bits >> 1u) & 0x5555u);
    uint groups = (pairs & 0x3333u) + ((pairs >> 2u) & 0x3333u);
    return float4(groups & 15u, (groups >> 4u) & 15u, (groups >> 8u) & 15u, groups >> 12u);
#else
    return float4(countbits(bits & 15u), countbits(bits & 240u), countbits(bits & 3840u), countbits(bits & 61440u));
#endif
}

// the eye depth over the far plane, for the history's disocclusion test (the filters read the prepass depth itself)
// source: own, manual 15 "Ambient occlusion"
float4 pack_occlusion(float3 bent, float visibility, float eye) {
#ifdef JAGE_AO_WORK
    return float4(is_sky(eye) ? 1.0 : 0.0, eye - gParams.max_distance, visibility, 1.0);
#else
    return float4(octahedral_encode(bent), visibility, eye * gParams.proj.y);
#endif
}
// Depth times far distance (source: own, manual 15 "Ambient occlusion")
float texel_eye(float4 t) { return t.w * gParams.proj.w; }
// source: own, manual 15 "Ambient occlusion"
float3 unpack_bent(float4 t) { return octahedral_decode(t.xy); }

// the horizon search at prepass pixel p: oct bent normal, visibility, eye depth; `turn` rotates the slices and offsets the steps
// source: jimenez2016, visibility-mask2023, own, manual 15 "Ambient occlusion"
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
    if (eye >= gParams.max_distance) return pack_occlusion(normalize(n), 1.0, eye);  // the final normalization at zero fade
#ifdef JAGE_AO_WORK
    return pack_occlusion(n, 0.0, eye);  // visibility zero marks entry into the search
#else
    uint slices = min(gParams.slices, 8u), steps = min(gParams.steps, 32u);
    float rotation = frac(gradient_noise(noise_at) + turn.x);
    float jitter = frac(gradient_noise(float2(-noise_at.y, noise_at.x)) + turn.y);
    float falloff_from = radius * (1.0 - gParams.ao.y);
    float falloff_scale = 1.0 / max(radius - falloff_from, 1e-4);
    uint levels = pyramid_levels(gParams.pyramid);
    float scale = depth_scale(eye);
    // Allow for rounding in the depth gather and both reconstructed positions.
    float plane_error = (8.0 * 1.192092896e-7) * max(eye, scale);
    float thickness = min(radius, gParams.thickness * (max(scale, min(radius, 1.0)) / 3.0));
    float support_width = 0.0125 * scale * (orthographic() ? 1.0 : min(1.0, gParams.source.y / gParams.ao.z));
    float facing = dot(n, v);
    float isolated = min(radius, thickness * (0.1 / max(facing * facing, 0.0625)));
    // At the default thickness, limit the extra span from a neighbour to a 48-pixel footprint.
    float focal_pixels = orthographic() ? gParams.source.y : gParams.ao.z;
    float supported_span = max(isolated, thickness * min(1.0, 960.0 / focal_pixels));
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
        float min_height = max(1e-5 * projected_length, plane_error);
        float cos_n = dot(n, v) / projected_length, sin_n = dot(n, o) / projected_length;
        float3 tangent = cos_n * o - sin_n * v;
        uint blocked = 0u;
        for (uint side = 0u; side < 2u; ++side) {
            float toward = side == 0u ? 1.0 : -1.0;
            float4 outer = 0.0;  // position in the slice, front sector and falloff of the next tap out
            bool adjacent = false;
            for (uint remaining = steps; remaining > 0u; --remaining) {
                float f = (float(remaining - 1u) + jitter) / float(steps);
                float distance = 1.0 + f * f * (pixels - 1.0);
                float2 at = centre + toward * d * distance;
                int2 q = int2(floor(at));
                if (any(q < int2(0, 0)) || any(q >= source_size())) continue;
                // Distance is at least one pixel. Its exponent gives the integer log directly.
                uint level = min(uint(max(int(asuint(distance) >> 23u) - 131, 0)), levels - 1u);
                float2 sample_centre;
                float z = sample_depth(level, at, sample_centre);
                if (is_sky(z)) { adjacent = false; continue; }
                float3 delta = view_position(sample_centre * gParams.source.zw, z) - pos;
                float height = dot(delta, n);
                float len2 = dot(delta, delta);
                if (height <= min_height || len2 >= radius * radius || len2 < 1e-10) { adjacent = false; continue; }
                float up = height / projected_length;
                float2 offset = float2(dot(delta, o), dot(delta, v));
                float2 gap = abs(outer.xy - offset);
                bool supported = adjacent && gap.x >= support_width && gap.y <= thickness;
                float t = supported ? supported_span : isolated;
                float along = cos_n * offset.x - sin_n * offset.y;
                float back_up = up - t * cos_n;
                float front = sector(up, along);
                float back = back_up > 0.0 ? sector(back_up, along + t * sin_n) : (side == 0u ? 32.0 : 0.0);
                float fade = saturate((radius - sqrt(len2)) * falloff_scale);
                float inset = (back - front) * (0.5 * (1.0 - fade));
                // Join rising fronts on a continuous slope. A silhouette or a depth jump ends the run.
                bool rising = adjacent && front != back && toward * (front - outer.z) > 0.0 && gap.y <= 6.0 * gap.x;
                float start = rising ? lerp(front, outer.z, 0.5 * (fade + outer.w)) : front + inset;
                blocked |= covered_sectors(start, back - inset);
                outer = float4(offset, front, fade);
                adjacent = true;
            }
        }
        // Positive and negative angles about the projected normal, from the centre out.
        float4 sn = float4(0.19509032, 0.55557023, 0.83146961, 0.98078528);
        float4 cs = sn.wzyx;
        float4 left = cs * abs(sin_n * cs - cos_n * sn);
        float4 right = cs * abs(sin_n * cs + cos_n * sn);
        float4 left_free = left * free_counts(~blocked).wzyx;
        float4 right_free = right * free_counts((~blocked) >> 16u);
        float4 sum = right_free + left_free;
        visibility += projected_length * dot(sum, float4(1.0));
        open += projected_length * dot(left + right, float4(4.0));
        bent += projected * dot(sum, cs) + tangent * (projected_length * dot(right_free - left_free, sn));
    }
    // over the slices' unoccluded integrals: exactly 1 on open ground, so a clamp never biases the sum (ratio estimator)
    visibility = open > 1e-6 ? saturate(visibility / open) : 1.0;
    float3 b = dot(bent, bent) > 1e-12 ? normalize(bent) : n;
    visibility = pow(max(visibility, 1e-6), gParams.intensity);
    float fade = saturate((gParams.max_distance - eye) / max(0.1 * gParams.max_distance, 1e-3));
    visibility = lerp(1.0, visibility, fade);
    b = lerp(n, b, fade * min(gParams.intensity, 1.0));
    b = dot(b, b) > 1e-12 ? normalize(b) : n;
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
    return horizon(p, float2(t), gParams.noise, eye, prepass_normal(p));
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
    float2 at = (uv * gParams.source.xy - 0.5) / gParams.divider, f = frac(at);
    float tolerance = gParams.temporal.y, rounding = kDepthStep * gParams.proj.w, facing = dot(n, pos), held = 0.0, old = 0.0;
    float3 before = float3(0.0, 0.0, 0.0), now = unpack_bent(c);
    for (int k = 0; k < 4; ++k) {
        int2 o = int2(k & 1, k >> 1), q = int2(floor(at)) + o, place = clamp(q, int2(0, 0), last);
        float4 h = history.Load(int3(place, 0));
        float3 bent = unpack_bent(h);
        // the first row of a cube's top lies near the plane of its side: once the cube has moved on, it is no history of the side
        if (dot(bent, now) < kSameFace && !stood_still(input, history, place, last)) continue;
        float3 ray = view_position((float2(p) + 0.5 + (float2(q) - at) * gParams.divider) * gParams.source.zw, eye);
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
    float2 at = float2(p) / gParams.divider;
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
