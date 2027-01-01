// The water's screen-space reflection (manual 37): premultiplied light and weight (0: the map, kDry: no water)
import bindless;
import post_common;
#include "bindless_ops.slang"

struct ReflectionPush {
    uint front;           // the water pre-pass's linear view depth (1e30 none)
    uint normal;          // the water's world normal and perceptual roughness
    uint depth;           // the opaques' linear view depth
    uint color;           // the opaque colour at full size
    uint point_sampler;
    uint linear_sampler;
    uint steps;           // the march's steps over the ray's screen span
    uint refine;          // bisections after the first step behind the opaques
    float2 size;          // the camera's target in pixels
    float span;           // pixels per texel along each axis (2 at half resolution)
    float cone;           // the hit read over the reflected cone: 0.5 at most 4 pixels apart (High), 0.25 at most 8 (Medium), 0 a single point (low detail)
    uint mixed;           // 1: several samples a pixel, an edge pixel of the opaque colour holds what stands beside it too
    uint sky_depth;       // linear depth after late opaques
    uint trace_water;     // mark sky for the clipmap trace
    uint pad;
};
ConstantBuffer<ReflectionPush> gPush;

struct ReflectionParams {
    float4 right;         // the camera's right, w the projection's x scale
    float4 up;            // its up, w the projection's y scale
    float4 forward;       // its forward, w the far plane
    float4 offset;        // the projection's x and y offsets, near plane, reflected sky intensity
    float4 rim;           // inverse lengths of the four side planes' normals
    float4 sun;           // view direction and outer chord radius
    float4 moon;
};
ConstantBuffer<ReflectionParams> gParams;

// the alpha of a texel without water: a blend that reads it falls below 0
static const float kDry = -64.0;
// the metres of water a texel spans between which it goes over from its own normal to the level plane's
static const float kCoveredFrom = 2.0, kCoveredTo = 8.0;
// the slope spread of the micro-ripples below every texel: the cone read's least width (manual 37)
static const float kMicroSlope = 0.03;
static const float kSkyRim = 0.1391731;  // sine of eight degrees

// the view-space point at a pixel centre and linear depth: x right, y up, z forward
// Perspective projection and its inverse (source: own, manual 37 "Reflection per tier")
float3 view_point(float2 pixel, float depth) {
    float2 ndc = float2(pixel.x / gPush.size.x * 2.0 - 1.0, 1.0 - pixel.y / gPush.size.y * 2.0);
    return float3((ndc.x + gParams.offset.x) / gParams.right.w, (ndc.y + gParams.offset.y) / gParams.up.w, 1.0) * depth;
}
// a view-space point's pixel coordinates
// Perspective projection and its inverse (source: own, manual 37 "Reflection per tier")
float2 to_pixel(float3 v) {
    float2 ndc = float2(gParams.right.w * v.x / v.z - gParams.offset.x, gParams.up.w * v.y / v.z - gParams.offset.y);
    return float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * gPush.size;
}
// a hit: behind the opaque surface by less than its assumed thickness and `dz`, the depth a step covers
// source: own, manual 37 "Reflection per tier"
bool behind(float z, float scene, float dz) { return scene < gParams.forward.w * 0.999 && z > scene && z - scene < max(0.25, 0.03 * scene) + dz; }
// source: own, manual 37 "Reflection per tier"
float opaque_depth(BindlessTexture2D depth, float2 s) { return depth.Load(int3(int2(clamp(s, float2(0.0, 0.0), gPush.size - 1.0)), 0)).r; }

// a ray in the target: its ends in pixels and as 1/z, the part of it the target holds
struct ScreenRay { float2 from, along; float k0, k1, end; };
// source: own, manual 37 "Reflection per tier"
ScreenRay screen_ray(float3 P, float3 R) {
    float near = gParams.offset.z, far = gParams.forward.w;
    float3 E = P + R * (R.z < 0.0 ? min(far, (near - P.z) / R.z * 0.999) : far);
    ScreenRay r;
    r.from = to_pixel(P);
    r.along = to_pixel(E) - r.from;
    r.k0 = 1.0 / P.z;
    r.k1 = 1.0 / E.z;
    float2 s0 = r.from, d = r.along;
    r.end = 1.0;
    if (d.x > 1e-6) r.end = min(r.end, (gPush.size.x - s0.x) / d.x);
    if (d.x < -1e-6) r.end = min(r.end, -s0.x / d.x);
    if (d.y > 1e-6) r.end = min(r.end, (gPush.size.y - s0.y) / d.y);
    if (d.y < -1e-6) r.end = min(r.end, -s0.y / d.y);
    r.end = max(r.end, 0.0);
    return r;
}

// the ray's first crossing behind an opaque surface past `start`: its pixel and the depth there, 0 without one
// source: own, manual 37 "Reflection per tier"
float3 first_crossing(BindlessTexture2D depth, ScreenRay r, float start) {
    float before = start, last_z = 1.0 / lerp(r.k0, r.k1, start), last_scene = gParams.forward.w, hit = -1.0, hit_dz = 0.0;
    // the steps grow quadratically: under a pixel at first, so a surface the water touches is met by every texel alike. The last one is the ray's
    // end, since a ray from near water goes on from some hundred metres to the far plane there. An offset per texel would let neighbours miss in turn
    for (uint n = 0u; n < gPush.steps && hit < 0.0; n += 4u) {
        float4 u = (float(n) + float4(0.5, 1.5, 2.5, 3.5)) / (float(gPush.steps) - 0.5);
        float4 positions = start + u * u * (r.end - start), depths;
        [unroll]
        for (int k = 0; k < 4; ++k) depths[k] = opaque_depth(depth, r.from + r.along * positions[k]);
        // A gap can hide a closer crossing than the first direct hit of the four.
        for (int k = 0; k < 4 && hit < 0.0; ++k) {
            float t = positions[k], z = 1.0 / lerp(r.k0, r.k1, t), scene = depths[k];
            float dz = abs(z - last_z), gone = last_scene + max(0.25, 0.03 * last_scene) + dz;
            if (behind(z, scene, dz)) hit = t;
            // past the depth of what stood there a step ago, and that is gone from the screen: the ray may have met it in between
            float lo = before, hi = t;
            for (uint b = 0u; b < gPush.refine && hit < 0.0 && last_scene < z && scene > gone; ++b) {
                float mid = 0.5 * (lo + hi);
                float mz = 1.0 / lerp(r.k0, r.k1, mid);
                float mscene = opaque_depth(depth, r.from + r.along * mid);
                if (behind(mz, mscene, dz)) hit = mid;
                else if (mz <= mscene && mscene < gone) lo = mid;
                else hi = mid;
            }
            if (hit < 0.0) { before = t; last_z = z; last_scene = scene; }
            else hit_dz = dz;
        }
    }
    if (hit < 0.0) return float3(0.0, 0.0, 0.0);
    // the crossing between the last step in front of the opaques and the first behind them
    float lo = before, hi = hit;
    for (uint b = 0u; b < gPush.refine; ++b) {
        float mid = 0.5 * (lo + hi);
        if (behind(1.0 / lerp(r.k0, r.k1, mid), opaque_depth(depth, r.from + r.along * mid), hit_dz)) hi = mid;
        else lo = mid;
    }
    float2 hit_px = clamp(r.from + r.along * hi, float2(0.0, 0.0), gPush.size - 1.0);
    float hit_scene = opaque_depth(depth, hit_px);
    if (!behind(1.0 / lerp(r.k0, r.k1, hi), hit_scene, hit_dz)) return float3(0.0, 0.0, 0.0);
    return float3(hit_px, hit_scene);
}

// What stands in for the sky where a ray without a crossing goes out of sight: the thing that hides it from the horizon up to its end or, for
// far water, the bank whose foot shows at the horizon under that thing. 0 at an open horizon: a thing before the sky alone has sky around it
float3 out_of_sight(BindlessTexture2D depth, ScreenRay r, float3 P, float3 up, float level) {  // source: own, manual 37 "Reflection per tier"
    float far = gParams.forward.w * 0.999;
    float2 at = clamp(r.from + r.along, float2(0.0, 0.0), gPush.size - 1.0), foot = r.from + 0.5 * r.along;
    float scene = opaque_depth(depth, at), bank = opaque_depth(depth, foot);
    if (r.end < 1.0 || scene >= far || bank >= far) return float3(0.0, 0.0, 0.0);
    if (bank > 2.0 / (r.k0 + r.k1)) {
        if (level == 0.0 || scene >= bank) return float3(0.0, 0.0, 0.0);
        at = foot;
        scene = bank;
    }
    return dot(view_point(at, scene) - P, up) > 0.0 ? float3(at, scene) : float3(0.0, 0.0, 0.0);
}

// The pixel an object's light is read at. With several samples an edge pixel holds the object's depth and a share of what stands beside it
// in the picture, which the water does not mirror there: its light comes from one pixel further into the object
float2 object_pixel(BindlessTexture2D depth, float2 at, float scene) {  // source: own, manual 37 "Reflection per tier"
    if (gPush.mixed != 0u) {
        float reach = max(0.25, 0.03 * scene);
        float left = opaque_depth(depth, at - float2(1.0, 0.0)) - scene, right = opaque_depth(depth, at + float2(1.0, 0.0)) - scene;
        if (left > reach && abs(right) <= reach) at.x += 1.0;
        else if (right > reach && abs(left) <= reach) at.x -= 1.0;
    }
    return at;
}
float3 opaque_light(float2 at) { return sample_level(gPush.color, gPush.point_sampler, (floor(at) + 0.5) / gPush.size, 0.0).rgb; }  // source: own, manual 37 "Reflection per tier"

// what a direction meets above the water: one past the horizon meets the water again and goes on from there upwards
// source: own, manual 37 "Reflection per tier"
float3 off_the_water(float3 R, float3 up) { return R - 2.0 * min(dot(R, up), 0.0) * up; }

// the widest cone, in pixels of a picture of up to 1080 lines; of more lines the same angle, by as many reads. Far water's is wider by kFarCone
static const float kConePixels = 40.0, kFarCone = 4.0;
struct ConeSum { float3 light; float hit, total, lost; float2 lost_px; };
// One read of the cone: a read off the screen, below the horizon or on a bed behind the hit lowers the coverage alone; the hit
// object's own part under the water drops out
void cone_read(inout ConeSum sum, BindlessTexture2D depth, float2 uv, float share, float3 P, float3 up, float hit_scene) {  // source: own, manual 37 "Reflection per tier"
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) { sum.total += share; return; }
    float2 at = clamp(uv * gPush.size, float2(0.0, 0.0), gPush.size - 1.0);
    float scene = opaque_depth(depth, at);
    float3 seen = view_point(at, scene);
    bool sky = scene >= gParams.forward.w * 0.999;
    float weight = sky ? smoothstep(0.0, 0.02, dot(normalize(seen), up)) : (dot(seen - P, up) > 0.0 ? 1.0 : 0.0);
    bool bed = !sky && weight <= 0.0 && scene > hit_scene + max(0.25, 0.03 * hit_scene);
    if (sky || bed) sum.total += share;
    if (bed) { sum.lost += share; sum.lost_px = at; }
    if (weight <= 0.0) return;
    float3 light = opaque_light(sky ? at : object_pixel(depth, at, scene));
    if (!all(isfinite(light))) return;
    sum.light += max(light, float3(0.0, 0.0, 0.0)) * (weight * share);
    sum.hit += weight * share;
    if (!sky) sum.total += weight * share;
}
// the reads of one of the cone's axes, `width` pixels long along `axis`, both ways from the hit and lighter towards the rim
// source: own, manual 37 "Reflection per tier"
void cone_line(inout ConeSum sum, BindlessTexture2D depth, float2 uv, float2 axis, float width, float share, float3 P, float3 up, float hit_scene) {
    int count = clamp(int(ceil(0.25 * gPush.cone * width)), 1, 10);
    for (int k = 2; k < 2 * count + 2; ++k) {  // one read in the text for all of them: on WGSL each is a ladder of its own
        float out_to = float(k / 2) / float(count), rim = share * (1.0 - 0.5 * out_to * out_to);
        cone_read(sum, depth, uv + axis * ((k & 1) == 0 ? 0.5 * out_to : -0.5 * out_to) / gPush.size, rim, P, up, hit_scene);
    }
}

// A cloud at infinity projects by direction alone. The disc and its filter footprint belong to the water's glint.
// source: own, manual 37 "Reflection per tier"
float4 reflected_sky(float3 R, float3 up, float share, float roughness, float removed) {
    if (gParams.offset.w <= 0.0 || R.z <= 1e-5) return float4(0.0);
    float2 at = float2(gParams.right.w, gParams.up.w) * R.xy - gParams.offset.xy * R.z;
    float4 side = float4(R.z + at, R.z - at) * gParams.rim;
    float edge = min(min(side.x, side.y), min(side.z, side.w));
    float spread = roughness * roughness + 2.0 * removed;
    float weight = share * smoothstep(0.0, kSkyRim, edge) * (1.0 - smoothstep(0.03, 0.16, spread));
    if (weight <= 0.0) return float4(0.0);
    float2 pixel = (float2(0.5, -0.5) * at / R.z + 0.5) * gPush.size;
    float2 uv = pixel / gPush.size;
    float4 z = bindless_gather_red(gPush.sky_depth, gPush.point_sampler, uv);
    if (any(z < gParams.forward.w * 0.999)) return float4(0.0);
    float footprint = 3.0 / (gParams.up.w * gPush.size.y);
    weight *= smoothstep(0.0, footprint, dot(R, up));
    float disc = min(length(R - gParams.sun.xyz) - gParams.sun.w, length(R - gParams.moon.xyz) - gParams.moon.w);
    weight *= smoothstep(footprint, 2.0 * footprint, disc);
    if (weight <= 0.0) return float4(0.0);
    float3 light = sample_level(gPush.color, gPush.linear_sampler, uv, 0.0).rgb;
    if (!all(isfinite(light))) return float4(0.0);
    return float4(max(light, 0.0) * (weight * gParams.offset.w), gPush.trace_water != 0u ? -weight : weight);
}

// source: own, manual 37 "Reflection per tier"
[shader("fragment")]
float4 fsReflect(FullscreenOut i) : SV_Target0 {
    // a texel reflects the first pixel of its block
    float2 pixel = floor(i.position.xy) * gPush.span + 0.5;
    int2 at = int2(min(pixel, gPush.size - 1.0));
    float water = bindless_load(gPush.front, int3(at, 0)).r;
    BindlessTexture2D depth = bindless_texture_ref(gPush.depth);
    // the pre-pass draws the water behind an opaque too: a ray from there would miss and lighten the foot of what hides it
    if (water > 1e29 || water < 0.0 || opaque_depth(depth, pixel) < water * 0.9999 - 0.005) return float4(0.0, 0.0, 0.0, kDry);
    float4 nr = bindless_load(gPush.normal, int3(at, 0));
    float3 P = view_point(pixel, water);
    float3 V = -normalize(P);
    // The metres of water spanned by one reflection texel.
    float3 up = float3(gParams.right.y, gParams.up.y, gParams.forward.y);
    float covered = length(P) * 2.0 * gPush.span / (gParams.up.w * gPush.size.y * max(abs(dot(V, up)), 1e-4));
    float level = smoothstep(kCoveredFrom, kCoveredTo, covered);
    // the spread of the averaged normals tells a far calm water from waves; without them the distance alone does
    float sky_share = gPush.cone > 0.0 ? 1.0 : 1.0 - level;
    // the ray leaves the normal averaged over about 4 pixels, and the turn that takes away widens the cone; texels beside the water count as this one
    float3 nw = nr.xyz;
    float removed = 0.0;
    if (gPush.cone > 0.0) {
        float3 quarter[4];
        float3 sum = float3(0.0, 0.0, 0.0);
        [unroll]
        for (int q = 0; q < 4; ++q) {
            float2 o = float2((q & 1) != 0 ? 1.75 : -1.75, (q & 2) != 0 ? 1.75 : -1.75);
            float2 quv = clamp((float2(at) + 0.5 + o) / gPush.size, 0.5 / gPush.size, 1.0 - 0.5 / gPush.size);
            float4 n = sample_level(gPush.normal, gPush.linear_sampler, quv, 0.0);
            quarter[q] = n.w <= 1.0 ? n.xyz : nr.xyz;  // a share without water lifts w over every roughness
            sum += quarter[q];
        }
        nw = normalize(sum);
        removed = length(nr.xyz - nw);
        [unroll]
        for (int k = 0; k < 4; ++k) removed = max(removed, length(quarter[k] - nw));
    }
    // a texel that spans many ripples mirrors about their plane and reads their turn as a wider cone: with a normal each, neighbours hit apart.
    // A steep sheet has no level plane and fades
    float flatness = smoothstep(0.8, 0.9, nw.y);
    float confidence = 1.0 - level * (1.0 - flatness);
    level *= flatness;
    if (confidence == 0.0 && (sky_share == 0.0 || gParams.offset.w <= 0.0)) return float4(0.0);
    float3 plane = normalize(lerp(nw, float3(0.0, 1.0, 0.0), level));
    removed += length(plane - nw);
    nw = plane;
    float3 N = normalize(float3(dot(nw, gParams.right.xyz), dot(nw, gParams.up.xyz), dot(nw, gParams.forward.xyz)));
    if (dot(N, V) < 0.0) N = normalize(N - V * dot(N, V) * 1.01);
    float3 R = off_the_water(reflect(-V, N), up);
    float3 crossing = float3(0.0, 0.0, 0.0);
    if (confidence > 0.0) {
        ScreenRay ray = screen_ray(P, R);
        crossing = first_crossing(depth, ray, 0.0);
        // the rays traced after this pass know what stands there
        if (crossing.z <= 0.0 && gPush.trace_water == 0u) crossing = out_of_sight(depth, ray, P, up, level);
    }
    float2 hit_px = crossing.xy;
    float hit_scene = crossing.z;
    // The pixel holding the contact can straddle the plane.
    float3 H = view_point(hit_px, hit_scene);
    if (hit_scene <= 0.0 || dot(H - P, up) <= -2.0 * H.z / (gParams.up.w * gPush.size.y)) return reflected_sky(R, up, sky_share, nr.w, removed);
    // one pixel alone: a filtered read bleeds the dark ground beside a thin object into it
    float2 hit_uv = (floor(hit_px) + 0.5) / gPush.size;
    float3 colour = opaque_light(object_pixel(depth, hit_px, hit_scene));
    if (!all(isfinite(colour))) return float4(0.0, 0.0, 0.0, 0.0);
    colour = max(colour, float3(0.0, 0.0, 0.0));
    float2 uv = hit_px / gPush.size;
    float coverage = 1.0;
    // the reflected cone, twice the slopes' turn about the texel wide along the picture's up and narrower across it by the view's grazing
    // angle, is read at most 2 pixels apart (4 at 2160 lines), so a hull's edge softens and a small bright source spreads over the water (manual 37)
    if (gPush.cone > 0.0) {
        // the micro-ripples no texel resolves widen it by kMicroSlope
        float turn = 2.0 * removed + nr.w * nr.w + kMicroSlope;
        float along = min(2.0 * turn * length(H - P) / max(H.z, 1e-3) * gParams.up.w * gPush.size.y * 0.5, kConePixels * max(gPush.size.y / 1080.0, 1.0) * lerp(1.0, kFarCone, level));
        if (along > 0.75) {
            float across = along * max(abs(dot(V, up)), 0.06);
            float2 rise = float2(up.x, -up.y);
            rise = length(rise) > 1e-4 ? normalize(rise) : float2(0.0, 1.0);
            ConeSum sum;
            sum.light = colour;
            sum.hit = sum.total = 1.0;
            sum.lost = 0.0;
            sum.lost_px = hit_px;
            for (int a = 0; a < (across > 0.75 ? 2 : 1); ++a) {
                float2 axis = a == 0 ? rise * along : float2(rise.y, -rise.x) * across;
                cone_line(sum, depth, hit_uv, axis, a == 0 ? along : across, a == 0 ? 1.0 : 0.6, P, up, hit_scene);
            }
            // beside a thin thing the screen shows the bed where the water mirrors what stands further back: a second ray finds it
            if (sum.lost > 0.0) {
                float3 delta = view_point(sum.lost_px, H.z) - P;
                float3 L = off_the_water(delta / max(length(delta), 1e-6), up);
                if (L.z > 1e-4) {
                    ScreenRay r = screen_ray(P, L);
                    float past = saturate((r.k0 - 1.0 / (H.z + max(0.25, 0.03 * H.z))) / max(r.k0 - r.k1, 1e-12));
                    float3 next = first_crossing(depth, r, min(past, r.end));
                    float3 tc = opaque_light(object_pixel(depth, next.xy, next.z));
                    if (next.z > 0.0 && dot(view_point(next.xy, next.z) - P, up) > 0.0 && all(isfinite(tc))) {
                        sum.light += max(tc, float3(0.0, 0.0, 0.0)) * sum.lost;
                        sum.hit += sum.lost;
                    }
                }
            }
            colour = sum.light / sum.hit;
            coverage = sum.hit / sum.total;
        }
    }
    // the weight: faded at the screen's edges, on rough water (the probe's filtered mips take over) and on rays back towards the camera. A side
    // takes only rays that move towards it: a ray that stays in its column leaves the picture with its own pixel
    float outward = (uv.x - pixel.x / gPush.size.x) * (uv.x < 0.5 ? -1.0 : 1.0);
    float edge = saturate(min(min(uv.x, 1.0 - uv.x) / clamp(2.0 * outward, 1e-4, 0.06), min(uv.y, 1.0 - uv.y) / 0.06));
    float weight = confidence * edge * (1.0 - smoothstep(0.3, 0.6, nr.w)) * saturate(1.0 + R.z * 4.0) * coverage;
    return float4(colour * weight, weight);
}
