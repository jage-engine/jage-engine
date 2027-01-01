// The temporal method's resolve (manual 15): the jittered frame blended into the camera's history, pass aa-temporal.
#define JAGE_SLOTS_2D 7
import bindless;
import post_common;
#include "bindless_ops.slang"
#include "half_store.slang"

struct ResolvePush { uint color; uint depth; uint motion; uint history; uint count; uint prev_motion; uint prev_depth; uint linear_sampler; uint point_sampler; uint pad0; uint pad1; uint pad2; };
ConstantBuffer<ResolvePush> gPush;

struct ResolveParams {
    float4 size;           // render width, height, 1 / width, 1 / height
    float4 state;          // x pre-exposure over the last frame's, y 1 on a reset frame, z the debug view (25, 26 or 0), w the frame index since the reset
    float4 lens;           // the raster projection's P00, P11 and third column x, y (orthographic: the translation)
    float4 range;          // x the far plane, y 1 when orthographic, z and w the projection's depth row (scale, offset)
    float4 jitter;         // xy the last frame's jitter less this frame's, in uv; z 1: no clip and no rejection, the scenes' floor; w 1 / pre-exposure
    float4x4 to_previous;  // this frame's view space into the last frame's clip space, both without jitter
    float4x4 to_earlier;   // the same into the clip space of the frame before that
    float4 offset;         // xy this frame's jitter in pixels
};
ConstantBuffer<ResolveParams> gParams;

struct ResolveOut {
    float4 color : SV_Target0;  // the resolved scene colour, the next frame's history
    float count : SV_Target1;   // the pixel's accumulated frames over 255
    float4 shown : SV_Target2;  // the same for the rest of the frame, its young edges smoothed
};
struct ResolveViewOut {
    float4 color : SV_Target0;
    float count : SV_Target1;
    float4 shown : SV_Target2;
    float4 view : SV_Target3;   // debug view 25 or 26
};

static const float kCountCap = 31.0;        // earlier frames a pixel counts at most: the current one's share ends at 1 / 32
static const float kFloorAtRest = 1.0 / 32.0, kFloorMoving = 0.4, kFloorMotion = 8.0;  // the current frame's least share, at rest and from 8 pixels of motion
#if JAGE_TEMPORAL_HIGH
static const float kFloorMovingCell = 0.6;
#endif
static const float kRestartReactive = 0.75; // a reactive value from here on restarts the pixel's count
static const float kDepthTolerance = 0.03, kDepthTolerancePerPixel = 0.005, kDepthToleranceMotion = 16.0;
static const float kClipGamma = 1.0, kClipGammaAtRest = 1.5, kRestMotion = 0.1;
static const float kClipRoom = 0.06, kClipRoomLow = 0.03;  // the clip box's least half extent, of the window's luminance
static const float kLargestHalf = 65504.0;
// the count's store: the frames in the low five bits, then a thin line at rest, above them how long an edge's pixel keeps its history
static const uint kCountMask = 31u, kThinLine = 32u, kEdgeLife = 3u, kEdgeTick = 6u;
static const float kDropReactive = 0.9;  // of a pixel under something in the air, whose stored value lies above 1
static const float kEdgeReactive = 0.125;  // a surface up to this reactive value marks its edge
static const int kEdgeReach = 8;         // texels an edge is followed to each side
static const float kYoungFrom = 0.26, kYoungFull = 0.32;  // 1 / (frames held + 1): the frames without a history and the two after it show their edges smoothed
static const float kGroundFrom = 0.05, kGroundFull = 0.15;  // the figure's part in an outline pixel's history: up to the first its ground sample goes with the ground, from the second on with the outline
static const float kEdgeContrast = 0.05, kEdgeLeast = 0.003;  // of the brighter side, and at least: a step that counts as an edge

// source: own, manual 15 "The resolve"
[shader("vertex")]
FullscreenOut vsMain(uint id : SV_VertexID) { return fullscreen_vertex(id); }

// source: malvar2008
float3 to_ycocg(float3 c) { return float3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b, 0.5 * c.r - 0.5 * c.b, -0.25 * c.r + 0.5 * c.g - 0.25 * c.b); }
// source: malvar2008
float3 from_ycocg(float3 y) { float t = y.x - y.z; return float3(t + y.y, y.x + y.z, t - y.y); }
// bright samples weigh less: c / (1 + scene luminance), undone after the blend; the luminance without the frame's pre-exposure
// source: reinhard2002, own, manual 15 "The resolve"
float4 compress(float4 c) { return float4(c.rgb / (1.0 + luminance(c.rgb) * gParams.jitter.w), c.a); }
// source: reinhard2002, own, manual 15 "The resolve"
float4 expand(float4 c) { return float4(light_within(c.rgb / max(1.0 - luminance(c.rgb) * gParams.jitter.w, 1.0 / kLargestHalf), kLargestHalf), c.a); }
// by the bits, which no float rule of a target touches: negative or not a number is 0, from `most` on (infinity too) it is `most`
// source: own, manual 15 "The resolve"
float3 guarded_to(float3 c, float most) { uint3 b = asuint(c); return select(b > 0x7F800000u, float3(0.0), select(b >= asuint(most), float3(most), c)); }
// source: own, manual 15 "The resolve"
float4 guarded(float4 c) { return float4(guarded_to(c.rgb, kLargestHalf), guarded_to(float3(c.a), 1.0).x); }
// Clamp to image bounds (source: own, manual 15 "The resolve")
int2 inside(int2 p) { return clamp(p, int2(0, 0), int2(gParams.size.xy) - 1); }
// source: own, manual 15 "The resolve"
float4 current_at(int2 p) { return compress(guarded(bindless_load(gPush.color, int3(inside(p), 0)))); }
// source: own, manual 15 "The resolve"
float depth_or_far(float d) { return d > 0.0 ? d : gParams.range.x; }
// source: own, manual 15 "The resolve"
float depth_at(int2 p) { return depth_or_far(bindless_load(gPush.depth, int3(inside(p), 0)).r); }

// Catmull-Rom over the 4x4 texels around uv from five bilinear taps (present.slang's form); the caller guards the sum
// source: twigg2003, sigg2005, own, manual 15 "The resolve"
float4 history_catmull_rom(float2 uv) {
    float2 size = gParams.size.xy;
    float2 pos = uv * size;
    float2 center = floor(pos - 0.5) + 0.5;
    float2 f = pos - center;
    float2 f2 = f * f;
    float2 f3 = f2 * f;
    float2 w0 = -0.5 * f3 + f2 - 0.5 * f;
    float2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
    float2 w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
    float2 w3 = 0.5 * f3 - 0.5 * f2;
    float2 w12 = w1 + w2;
    float2 t0 = (center - 1.0) / size;
    float2 t3 = (center + 2.0) / size;
    float2 t12 = (center + w2 / w12) / size;
    float4 c = sample_level(gPush.history, gPush.linear_sampler, float2(t12.x, t0.y), 0.0) * (w12.x * w0.y);
    c += sample_level(gPush.history, gPush.linear_sampler, float2(t0.x, t12.y), 0.0) * (w0.x * w12.y);
    c += sample_level(gPush.history, gPush.linear_sampler, t12, 0.0) * (w12.x * w12.y);
    c += sample_level(gPush.history, gPush.linear_sampler, float2(t3.x, t12.y), 0.0) * (w3.x * w12.y);
    c += sample_level(gPush.history, gPush.linear_sampler, float2(t12.x, t3.y), 0.0) * (w12.x * w3.y);
    float weight = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return c / weight;
}

// source: own, manual 15 "The resolve"
float4 history_at(float2 uv) {
    float4 h = history_catmull_rom(uv);
    return compress(guarded(float4(light_within(h.rgb * gParams.state.x, kLargestHalf), h.a)));
}
// source: own, manual 15 "The resolve"
float pace_weight(float apart, float larger) {
    float pass_until = 0.5 + 0.125 * larger, none_from = 1.0 + 0.25 * larger;
    return 1.0 - saturate((apart - pass_until) / (none_from - pass_until));
}

// the history moved towards `to` until it lies inside the box
// source: pharr2023, own, manual 15 "The resolve"
float3 clip_towards(float3 history, float3 to, float3 low, float3 high) {
    float3 d = history - to;
    float3 room = max(float3(d.x > 0.0 ? high.x - to.x : to.x - low.x, d.y > 0.0 ? high.y - to.y : to.y - low.y, d.z > 0.0 ? high.z - to.z : to.z - low.z), 0.0);
    float3 need = abs(d);
    float t = 1.0;
    if (need.x > room.x) t = min(t, room.x / need.x);
    if (need.y > room.y) t = min(t, room.y / need.y);
    if (need.z > room.z) t = min(t, room.z / need.z);
    return to + d * t;
}

// source: own, manual 15 "The resolve"
float2 uv_of(float4 clip) { float2 ndc = clip.xy / clip.w; return float2(0.5 + 0.5 * ndc.x, 0.5 - 0.5 * ndc.y); }

// source: own, manual 15 "The resolve"
float2 motion_before(float2 motion, float2 at, float4 before, float4 earlier) {
    if (min(before.w, earlier.w) <= 0.0) return motion;
    return motion + 2.0 * uv_of(before) - uv_of(earlier) - (at - gParams.offset.xy * gParams.size.zw);
}
// source: own, manual 15 "The resolve"
float4 view_point(float2 at, float depth) {
    float2 ndc = float2(at.x * 2.0 - 1.0, 1.0 - at.y * 2.0);
    float2 xy = gParams.range.y != 0.0 ? (ndc - gParams.lens.zw) / gParams.lens.xy : (ndc + gParams.lens.zw) * depth / gParams.lens.xy;
    return float4(xy, -depth, 1.0);
}
static const int2 kAround[9] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1), int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1)};

// source: jimenez2012, own, manual 15 "The resolve"
float4 edge_smoothed(int2 p, float4 own) {
    float4 n = current_at(p + int2(0, -1)), s = current_at(p + int2(0, 1)), w = current_at(p + int2(-1, 0)), e = current_at(p + int2(1, 0));
    float3 nw = current_at(p + int2(-1, -1)).rgb, ne = current_at(p + int2(1, -1)).rgb, sw = current_at(p + int2(-1, 1)).rgb, se = current_at(p + int2(1, 1)).rgb;
    float across_y = 2.0 * length(n.rgb + s.rgb - 2.0 * own.rgb) + length(ne + se - 2.0 * e.rgb) + length(nw + sw - 2.0 * w.rgb);
    float across_x = 2.0 * length(e.rgb + w.rgb - 2.0 * own.rgb) + length(ne + nw - 2.0 * n.rgb) + length(se + sw - 2.0 * s.rgb);
    bool level = across_y >= across_x;
    float4 before = level ? n : w, after = level ? s : e;
    bool forward = distance(after.rgb, own.rgb) >= distance(before.rgb, own.rgb);
    float4 other = forward ? after : before;
    float3 rise = other.rgb - own.rgb;
    float squared = dot(rise, rise);
    if (sqrt(squared) < kEdgeContrast * max(luminance(own.rgb), luminance(other.rgb)) + kEdgeLeast) return own;
    int2 along = level ? int2(1, 0) : int2(0, 1), over = (level ? int2(0, 1) : int2(1, 0)) * (forward ? 1 : -1);
    // how far the edge goes on to each side, and which way it steps there: 0.5 away from the pixel, -0.5 into its row
    float2 reach = float2(kEdgeReach, kEdgeReach), turned = float2(0.0);
    for (int side = 0; side < 2; ++side) {
        int2 way = side == 0 ? -along : along;
        for (int k = 1; k <= kEdgeReach; ++k) {
            float near_side = saturate(dot(current_at(p + way * k).rgb - own.rgb, rise) / squared);
            float far_side = saturate(dot(current_at(p + way * k + over).rgb - own.rgb, rise) / squared);
            float middle = 0.5 * (near_side + far_side);
            if (abs(middle - 0.5) < 0.25) continue;
            // a step of three pixels or more is the surface's own corner
            int corner = 0;
            for (int m = 1; m <= 2; ++m) {
                float beyond = dot(current_at(p + way * k + over * (middle < 0.5 ? m + 1 : -m)).rgb - own.rgb, rise) / squared;
                if ((beyond > 0.5) == (middle > 0.5)) ++corner;
            }
            if (corner == 2) break;
            float2 found = float2(float(k - 1), middle < 0.5 ? 0.5 : -0.5);
            if (side == 0) { reach.x = found.x; turned.x = found.y; } else { reach.y = found.x; turned.y = found.y; }
            break;
        }
    }
    float height = reach.x == reach.y ? 0.5 * (turned.x + turned.y) : reach.x < reach.y ? turned.x : turned.y;
    float near_step = min(reach.x, reach.y);
    float line_at = height * (1.0 - (2.0 * near_step + 1.0) / (reach.x + reach.y + 1.0));
    // the sample lies the jitter's opposite off the pixel's middle
    float sample_at = -dot(gParams.offset.xy, float2(over));
    // without a step in reach nothing tells how far the surface goes into the pixel
    return lerp(own, other, saturate(-(line_at + sample_at)) * (1.0 - near_step / float(kEdgeReach)));
}

// source: salvi2016, own, manual 15 "The resolve"
ResolveViewOut resolve(float2 pixel_uv) {
    ResolveViewOut o;
    int2 p = int2(min(pixel_uv * gParams.size.xy, gParams.size.xy - 1.0));
    float2 uv = (float2(p) + 0.5) * gParams.size.zw;
    float4 center = current_at(p);
    if (gParams.state.y != 0.0) {
        // a reset frame: the pixel's own sample and a count of one
        o.color = guarded(expand(center));
        o.count = 1.0 / 255.0;
        o.shown = guarded(expand(edge_smoothed(p, center)));
        o.view = float4(0.0, 0.0, 0.0, 1.0);
        return o;
    }
#if JAGE_TEMPORAL_HIGH
    static const int kTaps = 9;
    static const int2 kOffsets[9] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1), int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1)};
#else
    static const int kTaps = 5;
    static const int2 kOffsets[5] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};
#endif
    // 1. the nearest surface of the window gives the pixel its motion; the window's colours give the bounds of step 5
    int2 nearest = int2(0, 0), farthest = int2(0, 0);
    float own_depth = depth_at(p), nearest_depth = own_depth, farthest_depth = own_depth;
    uint behind = 0u;  // the neighbours that lie behind the pixel's own surface, by tap
    float3 first = to_ycocg(center.rgb);
    float3 low = first, high = first, sum = first, squares = first * first;
    float alpha_low = center.a, alpha_high = center.a;
    for (int k = 1; k < kTaps; ++k) {
        float d = depth_at(p + kOffsets[k]);
        if (d < nearest_depth) { nearest_depth = d; nearest = kOffsets[k]; }
        if (d > farthest_depth) { farthest_depth = d; farthest = kOffsets[k]; }
        if (d > own_depth * (1.0 + kDepthTolerance)) behind |= 1u << uint(k);
        float4 c = current_at(p + kOffsets[k]);
        float3 y = to_ycocg(c.rgb);
        low = min(low, y); high = max(high, y);
        sum += y; squares += y * y;
        alpha_low = min(alpha_low, c.a); alpha_high = max(alpha_high, c.a);
    }
    float4 own = bindless_load(gPush.motion, int3(p, 0));
    float4 surface = bindless_load(gPush.motion, int3(inside(p + nearest), 0));
    float2 motion = surface.rg;
    bool drop = own.a > 1.0, surface_hidden = surface.a > 1.0;  // a drop hides the value of the surface behind it
    float reactive = saturate(own.a);
    float motion_pixels = length(motion * gParams.size.xy);

    // 2. the history where the surface was, brought to this frame's pre-exposure
    float2 history_uv = uv - motion;
    bool on_screen = all(history_uv >= float2(0.0)) && all(history_uv <= float2(1.0));
    int2 history_pixel = inside(int2(floor(history_uv * gParams.size.xy)));
    float4 history = history_at(history_uv);

    // the surface's point, and where it was in the two frames before had it stood still in the world
    float2 at = (float2(p + nearest) + 0.5) * gParams.size.zw;
    float4 point_now = view_point(at, nearest_depth);
    float4 before = mul(gParams.to_previous, point_now), earlier = mul(gParams.to_earlier, point_now);

    // 3. depth: the surface's depth in the last frame's view against the last frame's depths around the history position
    float depth_weight = 1.0;
#if JAGE_TEMPORAL_HIGH
    {
        float expected = gParams.range.y != 0.0 ? (gParams.range.w - before.z / max(before.w, 1e-5)) / gParams.range.z : before.w;
        // the four texels around where the last frame's raster sampled this point: on one surface their depths enclose it
        float4 stored = bindless_gather_red(gPush.prev_depth, gPush.point_sampler, history_uv + float2(nearest) * gParams.size.zw + gParams.jitter.xy);
        float4 d4 = float4(depth_or_far(stored.x), depth_or_far(stored.y), depth_or_far(stored.z), depth_or_far(stored.w));
        float farthest4 = max(max(d4.x, d4.y), max(d4.z, d4.w));
        float tolerance = (kDepthTolerance + kDepthTolerancePerPixel * min(motion_pixels, kDepthToleranceMotion)) * max(expected, 0.0);
        // only a surface that nothing there showed is new: what now stands before the last frame's is the clip's to bound
        depth_weight = expected <= farthest4 + tolerance ? 1.0 : 0.0;
    }
#endif

    // 4. velocity: the last frame's motion at the history position against what this surface's was then, without the camera's own change of pace
    float2 motion_then = motion_before(motion, at, before, earlier);
    float2 previous_motion = bindless_load(gPush.prev_motion, int3(history_pixel, 0)).rg;
    float apart_pixels = length((motion_then - previous_motion) * gParams.size.xy);
    bool edge = farthest_depth > nearest_depth * (1.0 + kDepthTolerance);
    uint stored_count = uint(round(bindless_load(gPush.count, int3(history_pixel, 0)).r * 255.0));
    // an edge pixel held the surface in some phases only: its vector may lie beside the history position
    // the ground an edge has just left must not go on with the history that followed the edge: there the vector furthest off counts
    bool left = !edge && (stored_count >> 6) == kEdgeLife;
    if (edge || left || length(own.rg * gParams.size.xy) > length(previous_motion * gParams.size.xy) + kRestMotion) {
        for (int k = 1; k < 9; ++k) {
            float2 m = bindless_load(gPush.prev_motion, int3(inside(history_pixel + kAround[k]), 0)).rg;
            float apart = length((motion_then - m) * gParams.size.xy);
            if (left ? apart > apart_pixels : apart < apart_pixels) { apart_pixels = apart; previous_motion = m; }
        }
    }
    float larger = max(motion_pixels, length(previous_motion * gParams.size.xy));
    // at rest on both frames nothing was uncovered: a depth apart there is the jitter on thin geometry
    if (larger < kRestMotion) depth_weight = 1.0;
    float velocity_weight = pace_weight(apart_pixels, larger);
    bool floor_run = gParams.jitter.z != 0.0;
    if (floor_run) { depth_weight = 1.0; velocity_weight = 1.0; }
    float history_weight = on_screen ? depth_weight * velocity_weight : 0.0;

    // an edge before a reactive ground keeps its history, also while no sample of the window meets it
    uint mark = history_weight > 0.0 ? stored_count >> 6 : 0u;
    if (mark > 0u && uint(gParams.state.w) % kEdgeTick == 0u) mark -= 1u;
    if (edge && !surface_hidden) mark = surface.a <= kEdgeReactive ? kEdgeLife : 0u;
    // a line at rest, thinner than the window: the ground behind it on both sides
    bool thin = mark > 0u && (stored_count & kThinLine) != 0u;
    if (edge && motion_pixels >= kRestMotion) thin = false;
    else if (edge && own_depth <= nearest_depth * (1.0 + kDepthTolerance)) thin = mark > 0u && ((behind & 6u) == 6u || (behind & 24u) == 24u);
    bool missed = thin && !edge && larger < kRestMotion;
    if (mark > 0u) reactive = edge && !surface_hidden ? min(reactive, saturate(surface.a)) : 0.0;
    if (drop) reactive = kDropReactive;

    // the ground goes another way than the outline before it
    float2 ground_motion = edge ? bindless_load(gPush.motion, int3(inside(p + farthest), 0)).rg : motion;
    bool passing = edge && length((ground_motion - motion) * gParams.size.xy) >= kRestMotion;

    // 5. the history clipped to the window's colours
    float3 history_y = to_ycocg(history.rgb);
#if JAGE_TEMPORAL_HIGH
    float3 mean = clamp(sum / float(kTaps), low, high);
    float3 sigma = sqrt(max(squares / float(kTaps) - mean * mean, 0.0));
    float gamma = motion_pixels < kRestMotion ? kClipGammaAtRest : kClipGamma;
    float3 box_low = max(mean - gamma * sigma, low), box_high = min(mean + gamma * sigma, high);
    float room = kClipRoom * mean.x;
    box_low = min(box_low, mean - room); box_high = max(box_high, mean + room);
    // where the ground passes, its new hue must not pull the brightness to the window's mean, which is a part figure and a part ground
    float3 clipped = passing ? clamp(history_y, box_low, box_high) : clip_towards(history_y, mean, box_low, box_high);
#else
    float room = kClipRoomLow * first.x;
    float3 box_low = low - room, box_high = high + room;
    float3 clipped = clamp(history_y, box_low, box_high);
#endif
    if (floor_run || missed) clipped = history_y;  // no sample met the line: the window's colours are the ground's alone
    float clipped_by = length(history_y - clipped);
    float history_alpha = clamp(history.a, alpha_low, alpha_high);

    // 6. the blend by the pixel's count, the motion's floor and the reactive value
    float n = float(stored_count & kCountMask) * history_weight;
    float moving_floor = kFloorMoving;
#if JAGE_TEMPORAL_HIGH
    moving_floor = lerp(kFloorMoving, kFloorMovingCell, saturate(own.b));
#endif
    float share = max(1.0 / (n + 1.0), lerp(kFloorAtRest, moving_floor, saturate(motion_pixels / kFloorMotion)));
    float young = saturate((1.0 / (n + 1.0) - kYoungFrom) / (kYoungFull - kYoungFrom));
    share = lerp(share, 1.0, reactive);
    float4 blended = lerp(float4(from_ycocg(clipped), history_alpha), center, share);
    // a ground sample beside the outline: a history that holds nothing of the figure is ground of earlier frames, so the pixel goes on with the ground
    float own_pixels = length(own.rg * gParams.size.xy);
    if (passing && !drop && !floor_run && own_depth > nearest_depth * (1.0 + kDepthTolerance) && length((own.rg - motion) * gParams.size.xy) >= 1.0 + 0.25 * max(own_pixels, motion_pixels)) {
        float3 rise = current_at(p + nearest).rgb - center.rgb;
        float held = history_weight > 0.0 ? saturate(dot(history.rgb - center.rgb, rise) / max(dot(rise, rise), 1e-9)) : 0.0;
        float to_ground = 1.0 - saturate((held - kGroundFrom) / (kGroundFull - kGroundFrom));
        if (to_ground > 0.0) {
            float2 ground_uv = uv - own.rg;
            int2 ground_pixel = inside(int2(floor(ground_uv * gParams.size.xy)));
            float4 own_point = view_point(uv, own_depth);
            float2 own_then = motion_before(own.rg, uv, mul(gParams.to_previous, own_point), mul(gParams.to_earlier, own_point));
            // the vector furthest off counts: where the figure stood no ground was seen
            float off = 0.0, longest = own_pixels;
            for (int k = 0; k < 9; ++k) {
                float2 m = bindless_load(gPush.prev_motion, int3(inside(ground_pixel + kAround[k]), 0)).rg;
                float apart = length((own_then - m) * gParams.size.xy);
                if (apart > off) { off = apart; longest = max(own_pixels, length(m * gParams.size.xy)); }
            }
            bool seen = all(ground_uv >= float2(0.0)) && all(ground_uv <= float2(1.0));
            float ground_frames = seen ? float(uint(round(bindless_load(gPush.count, int3(ground_pixel, 0)).r * 255.0)) & kCountMask) * pace_weight(off, longest) : 0.0;
            float ground_share = max(1.0 / (ground_frames + 1.0), lerp(kFloorAtRest, moving_floor, saturate(own_pixels / kFloorMotion)));
            float4 ground = history_at(ground_uv);
            ground = float4(from_ycocg(clamp(to_ycocg(ground.rgb), box_low, box_high)), clamp(ground.a, alpha_low, alpha_high));
            blended = lerp(blended, lerp(ground, center, lerp(ground_share, 1.0, saturate(own.a))), to_ground);
        }
    }
    o.color = expand(guarded(blended));
    o.color.rgb = guarded_to(rounded_by_noise(o.color.rgb, p, uint(gParams.state.w)), kLargestHalf);
    // the picture shows a young pixel with the current frame's edge smoothed; the history keeps the sample
    o.shown = o.color;
    if (young > 0.0) o.shown = guarded(expand(guarded(blended + (edge_smoothed(p, center) - center) * share * young)));
    float frames = reactive >= kRestartReactive ? 0.0 : min(floor(n + 0.5) + 1.0, kCountCap);
    o.count = (frames + float((thin ? kThinLine : 0u) + (mark << 6))) / 255.0;

    // debug view 25: the history's share; 26: why it was given up, by colour
    if (gParams.state.z == 25.0) {
        o.view = float4(float3(1.0 - share), 1.0);
    } else {
        float3 reason = float3(0.0, 0.0, saturate(clipped_by * 8.0));
        if (!on_screen) reason = float3(0.0, 1.0, 0.0);
        else if (depth_weight == 0.0) reason = float3(1.0, 0.0, 0.0);
        else if (velocity_weight < 1.0) reason = float3(1.0, 1.0, 0.0) * (1.0 - velocity_weight);
        o.view = float4(reason, 1.0);
    }
    return o;
}

// source: own, manual 15 "The resolve"
[shader("fragment")]
ResolveOut fsResolve(FullscreenOut i) {
    ResolveViewOut r = resolve(i.uv);
    ResolveOut o;
    o.color = r.color;
    o.count = r.count;
    o.shown = r.shown;
    return o;
}

// source: own, manual 15 "The resolve"
[shader("fragment")]
ResolveViewOut fsResolveView(FullscreenOut i) { return resolve(i.uv); }
