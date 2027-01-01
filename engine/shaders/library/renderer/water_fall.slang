// A waterfall: the falling sheet, the foam where it lands, the spray and the mist over it, the wet rock beside it.
// source: own, manual 37 "How it is drawn"
#define JAGE_SLOTS_2D_WGSL 11
import bindless;
import common;
import lighting;
import scene_clipmap_lookup;
import water_common;
import water_surface;
import water_under;
import cell_hash;
#include "instance_id.slang"
#include "records_ops.slang"
#include "water_light.slang"
#include "water_fall_shapes.slang"

// GpuWaterFall of water_material.hpp
struct FallRecord {
    float4 deep;      // the river's deep colour, its roughness
    float4 scatter;   // its scatter colour times the gain, its clarity
    float4 shallow;   // its shallow colour, its refraction
    float4 foam;      // its foam colour, what it draws (kSheet to kWet)
    float4 edge;      // the middle of the edge in the world, the width there
    float4 landing;   // the middle of the landing, the width there
    float4 along;     // the level way over the edge (xz), metres a second over it, seconds to the landing
    float4 water;     // metres a second at the landing, m2/s over each metre of the edge, metres of thickness it comes apart at, the seconds until the sheet has closed
    float4 gains;     // foam, spray, mist, wet
    float4 pool;      // metres the foam and the wet rock reach, how far the pool's level may wave, the pattern's seed, 1 with water below
    float4 drift;     // the pool's own flow (xz), the way across at the landing (xz)
    float4 carried;   // metres the pool's flow carries the foam; the spray's two pictures and their sampler
    float4 ledges[4]; // where it strikes the rock: metres across, below the edge and out from it, metres a second
};
FallRecord fall_record() {
    FallRecord r;
    r.deep = record_row(0); r.scatter = record_row(1); r.shallow = record_row(2); r.foam = record_row(3);
    r.edge = record_row(4); r.landing = record_row(5); r.along = record_row(6); r.water = record_row(7);
    r.gains = record_row(8); r.pool = record_row(9); r.drift = record_row(10); r.carried = record_row(11);
    r.ledges[0] = record_row(12); r.ledges[1] = record_row(13); r.ledges[2] = record_row(14); r.ledges[3] = record_row(15);
    r.edge.xyz -= gCamera.render_origin.xyz;
    r.landing.xyz -= gCamera.render_origin.xyz;
    return r;
}
static const float kSheet = 0.0, kPool = 1.0, kSpray = 2.0, kWet = 3.0;

struct VSOut {
    float4 position : SV_Position;
    float3 world_position : TEXCOORD0;
    float3 normal : NORMAL;
    float4 way : TEXCOORD1;   // the sheet's velocity and speed; a piece of spray: the place on it, its picture, how much it covers
    float4 at : TEXCOORD2;    // the sheet: metres across, seconds since the edge, metres inside its side, 64 times its layer plus how much the rock has torn it; a piece: its half height, its turn's cosine and sine
    float4 clip_now : TEXCOORD3;
    float4 clip_prev : TEXCOORD4;
    float view_depth : TEXCOORD5;
    float3 bounce : TEXCOORD6;
    float4 sky : TEXCOORD7;
    nointerpolation uint inst_flags : TEXCOORD8;
    nointerpolation uint material : TEXCOORD9;
    nointerpolation float weight : TEXCOORD11; // the loose layers remaining, or the pieces this one stands for
    float2 dense : TEXCOORD10; // the sheet: its thickness against the edge's, how far its columns still hold together
};

float3 flat_across(FallRecord r) { return float3(r.drift.z, 0.0, r.drift.w); }
float3 flat_along(FallRecord r) { return float3(r.along.x, 0.0, r.along.y); }

[shader("vertex")]
VSOut vsMain(float3 position : POSITION, float3 normal : NORMAL, float4 tangent : TANGENT, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1, float4 color : COLOR0, uint instance_id : SV_JageInstance) {
    Instance inst = instance_at(gPush.instance_base + instance_id);
    FallRecord r = fall_record();
    float3 camera = gCamera.position.xyz;
    VSOut o;
    const float2 fades = mul(inst.world_inverse_transpose, float4(1.0, 0.0, 0.0, 0.0)).xy;
    o.weight = fades.x;
    o.normal = normal;
    o.way = float4(0.0, 0.0, 0.0, 0.0);
    o.at = float4(0.0, 0.0, 0.0, 0.0);
    o.sky = kOpenSky;
    o.dense = float2(color.b * 2.0, color.a);
    o.bounce = float3(0.0, 0.0, 0.0);
    float3 world, before;
    if (r.foam.w < 0.5) {
        world = mul(inst.world, float4(position, 1.0)).xyz;
        // loose water flutters: the same place of the water a frame earlier flutters alike
        ClockCycles c = clock_cycles(gWater.water_clock, 3.0);
        float loose = min(0.02 * uv0.y * uv0.y * uv1.x, 0.12) * color.r;
        float wave = foam_noise(float2(uv0.x * 0.9, c.fraction - uv0.y * 3.0), uint2(uint(r.pool.z), c.whole)) - 0.5;
        world += normal * (loose * wave);
        before = world - tangent.xyz * (uv1.x * gWater.water_surface.w);
        // before the river's own surface along the camera's ray, so the picture of both is one
        float3 to_camera = camera - world;
        world += to_camera * min(0.02 / max(length(to_camera), 0.05) + 0.001, 0.25);
        o.way = float4(tangent.xyz, uv1.x);
        o.at = float4(uv0.x, uv0.y, uv1.y, 64.0 * floor(color.g * 255.0 + 0.5) + tangent.w);
        if (gWater.water_detail.x < 1.5) o.sky = clipmap_indirect<true>(world, normal, normal, clipmap_bounce_lit(), o.bounce);
    } else if (r.foam.w < 1.5) {
        // the box round what the foam can reach
        float2 half_size = float2(0.5 * r.landing.w + r.pool.x, r.pool.x) + 0.5 * r.carried.x;
        float3 down_flow = r.carried.x > 0.0 ? normalize(float3(r.drift.x, 0.0, r.drift.y)) * (0.5 * r.carried.x) : float3(0.0, 0.0, 0.0);
        world = r.landing.xyz + down_flow + flat_across(r) * (position.x * half_size.x) + flat_along(r) * (position.z * half_size.y) + float3(0.0, position.y * (r.pool.y + 0.5), 0.0);
        before = world;
    } else if (r.foam.w < 2.5) {
        Foot foot;
        foot.landing = r.landing.xyz; foot.across = flat_across(r); foot.along = flat_along(r);
        foot.width = r.landing.w; foot.hit = r.water.x; foot.energy = r.water.y * max(r.edge.y - r.landing.y, 0.0);
        foot.spray = r.gains.y; foot.mist = r.gains.z;
        foot.wind = gWater.water_wind.xy * min(gWater.water_wind.z * 0.35, 4.0);
        foot.seed = uint(r.pool.z); foot.clock = gWater.water_clock;
        foot.edge = r.edge.xyz; foot.ledges = r.ledges;
        const uint kind = uint(uv1.x + 0.5), index = uint(uv0.x + 0.5);
        const float3 weights = mul(inst.world_inverse_transpose, float4(0.0, 1.0, 0.0, 0.0)).xyz;
        const float fade = uv0.y < 0.5 ? 1.0 : (uv0.y < 1.5 ? fades.x : fades.y);
        o.weight = weights[kind] * fade;
        Piece now = piece_at(foot, index, kind, 0.0), was = piece_at(foot, index, kind, gWater.water_surface.w);
        float depth = max(-mul(gCamera.view, float4(now.place, 1.0)).z, 0.0);
        // never more than a third of the picture high, and gone before the camera stands in it
        float2 size = now.size * min(1.0, 0.4 * max(depth, 0.5) / max(gCamera.projection[1][1], 0.1) / now.size.y);
        float3 right = normalize(gCamera.view[0].xyz), up = normalize(gCamera.view[1].xyz);
        const float2 turned = piece_turn(now, kind, right, up);
        const float cs = turned.x, sn = turned.y;
        float3 corner = right * (position.x * size.x * cs - position.y * size.y * sn) + up * (position.x * size.x * sn + position.y * size.y * cs);
        world = now.place + corner;
        before = was.place + corner;
        o.normal = normalize(camera - now.place + float3(0.0, 1e-4, 0.0));
        o.way = float4(position.xy, now.frame, now.cover * smoothstep(0.7, 3.0, depth));
        o.at = float4(size.y, cs, sn, kMarks[kind]);
        o.dense = float2(now.seed, now.age);
        o.sky = clipmap_indirect<true>(now.place, o.normal, o.normal, clipmap_bounce_lit(), o.bounce);
        if (kind == kMist) {
            const float high = cloud_height(foot.energy);
            float3 sun = float3(0.0, 1.0, 0.0);
            if (gCamera.main_light != 0u) sun = -normalize(light_record(gCamera.main_light - 1u).direction_type.xyz);
            o.bounce += sample_sh(float3(0.0, 1.0, 0.0)) * clipmap_diffuse_visibility(o.sky, float3(0.0, 1.0, 0.0));
            o.normal.x = cloud_depth(world - foot.landing, foot.across, foot.along, foot.width, high, sun) * foot.spray;
            o.normal.y = exp(-0.5 * max(world.y - foot.landing.y, 0.0) / max(high, 0.5));
        }
        if (o.way.w <= 0.002 || o.weight <= 0.0) world = now.place;
    } else {
        // the box round the rock the fall can wet
        float3 middle = 0.5 * (r.edge.xyz + r.landing.xyz), span = abs(r.edge.xyz - r.landing.xyz);
        float3 along = flat_along(r), across = float3(-along.z, 0.0, along.x);
        float3 reach = float3(0.5 * max(r.edge.w, r.landing.w) + abs(dot(span, abs(across))) * 0.5 + r.pool.x, 0.5 * span.y + 1.5, 0.5 * dot(span, abs(along)) + r.pool.x);
        world = middle + across * (position.x * reach.x) + float3(0.0, position.y * reach.y, 0.0) + along * (position.z * reach.z);
        before = world;
    }
    o.position = mul(gCamera.view_projection, float4(world, 1.0));
    o.clip_now = o.position;
    o.clip_prev = mul(gCamera.prev_view_projection, float4(before, 1.0));
    o.world_position = world;
    o.view_depth = -mul(gCamera.view, float4(world, 1.0)).z;
    o.inst_flags = inst.flags;
    o.material = inst.material;
    return o;
}

// ---- the light on the falling water and its foam ----
struct FallLight { float3 sun_direction, sun, ambient, punctual, glint; float4 sky; };
FallLight light_on<let LOW : bool>(Surface sf, VSOut i, bool mist = false) {
    FallLight l;
    l.sun_direction = float3(0.0, 1.0, 0.0);
    l.sun = l.glint = float3(0.0, 0.0, 0.0);
    float shadow = 1.0;
    if (gCamera.main_light != 0u) {
        LightData light = light_record(gCamera.main_light - 1u);
        l.sun_direction = -normalize(light.direction_type.xyz);
        if (sf.receive_shadows != 0u) shadow = directional_shadow<LOW ? 0 : 1>(light, sf);
        l.sun = light.color_intensity.rgb * light.color_intensity.w * shadow * main_light_through(sf.position);
        if (asuint(light.spot.z) == 0u) l.sun = float3(0.0, 0.0, 0.0);
        l.glint = shade_light(sf, l.sun_direction, l.sun) * water_glint_fresnel(sf, l.sun_direction);
    }
    l.glint += additional_lights(sf, i.position.xy, i.view_depth, shadow, l.punctual);
    float3 bounce = i.bounce;
    l.sky = i.sky;
    if (!LOW) l.sky = clipmap_indirect<kBounceForm>(sf.position, sf.normal, sf.normal, clipmap_bounce_on(), bounce);
    l.ambient = mist ? bounce : sample_sh(float3(0.0, 1.0, 0.0)) * clipmap_diffuse_visibility(l.sky, float3(0.0, 1.0, 0.0)) + bounce;
    return l;
}
Surface water_at(float3 position, float3 N, float3 plane, float3 V, float roughness, uint flags) {
    Surface sf;
    sf.position = position;
    sf.normal = N;
    sf.geometric_normal = sf.vertex_normal = plane;
    sf.view = V;
    sf.occlusion = 1.0;
    init_brdf(sf, float3(0.0, 0.0, 0.0), 0.0, float3(0.02, 0.02, 0.02), 1.0 - roughness, true);
    sf.receive_shadows = (flags & kInstanceNoReceiveShadows) == 0u ? 1u : 0u;
    return sf;
}
// white water: light enters it from every side, `wrap` of the sun's from behind
float3 white_light(FallLight l, float3 N, float wrap) { return l.ambient + l.sun * saturate((dot(N, l.sun_direction) + wrap) / (1.0 + wrap)) + l.punctual; }

// metres a pixel spans at a view depth, from the camera and not from its neighbours
float pixel_metres(float depth) { float4 x = camera_pixel_x(); return length(x.xyz) * (x.w > 0.5 ? 1.0 : depth); }

// the point of the picture at a linear depth
float3 point_at(float2 pixel, float depth) {
    float3 back = normalize(gCamera.view[2].xyz), ray = view_ray(pixel);
    if (camera_pixel_x().w > 0.5) return gCamera.position.xyz + (ray + back) - back * depth;
    return gCamera.position.xyz + ray * depth;
}
// metres a place stands over the pool as its waves lie there now; without water behind it, over its level
float over_pool(float2 screen, float3 at, float level) {
    float front = front_at(screen);
    return front <= 0.0 || front > 1e29 ? at.y - level : clamp(at.y - point_at(screen * gCamera.viewport.xy, front).y, at.y - level - 0.6, at.y - level + 0.6);
}

// ---- the sheet ----
float4 shade_sheet<let LOW : bool>(VSOut i) {
    FallRecord r = fall_record();
    float2 screen = i.position.xy / gCamera.viewport.xy;
    float3 V = normalize(gCamera.position.xyz - i.world_position);
    float3 plane = normalize(i.normal), down = normalize(i.way.xyz + float3(0.0, -1e-4, 0.0)), across = normalize(cross(down, plane));
    if (dot(plane, V) < 0.0) plane = -plane;
    // the metres a pixel spans across the water and down it
    float2 slant = float2(dot(across, V), dot(down, V)), foot = pixel_metres(i.view_depth) / sqrt(max(1.0 - slant * slant, 0.0025));
    Falling f;
    f.breaks = r.water.z; f.closed = r.water.w; f.seed = uint(r.pool.z); f.clock = gWater.water_clock;
    const uint layer = uint(i.at.w / 64.0 + 0.001);
    // the water is kept: thinner the faster it falls and the wider it spreads
    const float speed = max(i.way.w, 0.5), thick = r.water.y * i.dense.x / speed;
    const float torn = i.at.w - 64.0 * float(layer), parted = parted_at(f.breaks, thick) + torn;
    const float scene_z = scene_depth_at(screen);
    if (scene_z + 0.05 < i.view_depth || i.dense.y <= 0.0 || (layer != 1u && layer != 3u && parted <= 0.4)) {
        discard; return float4(0.0, 0.0, 0.0, 0.0);
    }
    Sheet s = sheet_at<LOW>(f, float4(i.at.xyz, torn), speed, thick, layer, foot);
    s = merge_layers(s, i.weight, layer, parted, thick);
    // who looks up at the edge sees no river surface that would close it
    if (layer == 1u) s.cover = max(s.cover, s.film * saturate(-6.0 * V.y) * smoothstep(-0.06, 0.0, i.at.z));
    // the last of it goes under in the pool's own foam: closed, white, its light the level water's
    const float above = i.world_position.y - r.landing.y;
    const float over = above > 1.5 ? above : over_pool(screen, i.world_position, r.landing.y);
    float boiling = min(0.04 + 0.03 * (r.edge.y - r.landing.y), 0.9), low = min(r.pool.w, 1.0) * (1.0 - smoothstep(0.02, boiling, over)) * smoothstep(r.water.w, r.water.w + 0.2, i.at.y);
    // water in drops goes under as drops, no strand gets a foot
    low *= lerp(1.0, 0.15, smoothstep(0.4, 2.0, parted_at(f.breaks, thick)));
    s.cover = max(s.cover, low * smoothstep(0.1, 0.6, s.cover));
    s.white = max(s.white, s.cover * low * saturate(r.gains.x));
    // it goes under in a ragged line, is gone where its columns part, and before the camera cuts it
    float left_over = smoothstep(0.0, 0.7, i.dense.y) * (layer == 1u ? saturate((i.view_depth - 0.4) / 1.4) : smoothstep(0.8, 4.0, i.view_depth));
    if (over < 0.75) {
        const ClockCycles beat = clock_cycles(gWater.water_clock, 5.0);
        const float ragged = foam_noise(float2(i.at.x / 0.16, beat.fraction), uint2(uint(r.pool.z), 23u + beat.whole)), deep = (0.05 + 0.10 * ragged) * (1.0 + min(0.12 * (r.edge.y - r.landing.y), 4.0));
        left_over *= lerp(1.0, smoothstep(0.0, deep, over + 0.02), min(r.pool.w, 1.0) * smoothstep(r.water.w, r.water.w + 0.2, i.at.y));
    }
    s.cover *= left_over;
    s.white *= left_over;
    if (s.cover < 0.004) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    // the ripples of the river until the edge, then the falling water's own
    float3 N = normalize(plane - (across * s.slope.x + down * s.slope.y) * saturate(i.at.y / max(r.water.w, 1e-3)));
    N = normalize(lerp(N, float3(0.0, 1.0, 0.0), 0.85 * low));
    if (dot(N, V) < 0.0) N = normalize(N - V * dot(N, V) * 1.01);
    const float share = saturate(s.white / max(s.cover, 1e-3));  // of what is seen, white
    float NoV = saturate(dot(N, V)), roughness = max(lerp(r.deep.w, 0.35, share), 0.26 * saturate(i.at.y / max(r.water.w, 1e-3)));
    FallLight l = light_on<LOW>(water_at(i.world_position, N, plane, V, roughness, i.inst_flags), i);
    // the water the ray goes through: the river's at the edge, the sheet's own once it falls
    float under = max(scene_z - i.view_depth, 0.0);
    // rock that comes near to the water in the air thins it out before it cuts it
    const float clear_of_rock = lerp(1.0, saturate(under / 0.03), saturate(i.at.y / max(r.water.w, 1e-3) - 1.0));
    float3 falls = r.foam.rgb * sheet_light(s, across, down, plane, l.sun_direction, V, l.sun, l.ambient + l.punctual);
    // where it goes under it is the pool's foam
    falls = lerp(falls, r.foam.rgb * (0.62 * white_light(l, N, 0.3)), low);
#if !JAGE_WATER_DEBUG
    if (share == 1.0) {
        const float3 white = mix_medium(falls * gCamera.position.w, i.view_depth, i.world_position, 1.0, false, material_at(i.material).flags);
        return float4(white, s.cover * clear_of_rock);
    }
#endif
    float falling = saturate(i.at.y / max(r.water.w, 1e-3));
    float through = lerp(under, 1.4 * thick / max(abs(dot(plane, V)), 0.25), falling);
    // a ray that goes up behind the edge ends in the river's own water, not in what stands behind its bed
    const float climb = -V.y > 1e-3 ? (r.edge.y - i.world_position.y) / -V.y : -1.0;
    const float in_river = climb > 0.0 && climb * i.view_depth < under * length(gCamera.position.xyz - i.world_position) ? smoothstep(0.1, -0.1, dot(i.world_position - V * climb - r.edge.xyz, flat_along(r))) * step(i.world_position.y, r.edge.y) : 0.0;
    through = lerp(through, max(through, 4.0 * max(r.scatter.w, 0.1)), in_river);
    float2 bent = saturate(screen + N.xz * r.shallow.w * 0.04 * saturate(under * 0.5));
    if (scene_depth_at(bent) < i.view_depth) bent = screen;
    float3 left = exp(-float3(2.2, 0.8, 0.55) / max(r.scatter.w, 0.1) * through);
    float3 body = r.deep.rgb * (l.ambient + l.sun * saturate(l.sun_direction.y) * 0.3 + l.punctual * 0.3);
    float towards = pow(saturate(dot(l.sun_direction, -V) * 0.5 + 0.5), 4.0);
    body += r.scatter.rgb * (l.sun * towards * 0.3 + l.ambient * 0.25 + l.punctual * 0.25);
    float3 R = reflect(-V, N);
    float fresnel = 0.02 + 0.98 * pow(1.0 - NoV, 5.0);
    const float2 shares = clipmap_reflection_visibility(l.sky, R, N, roughness);
    float3 mirror = environment_reflection(normalize(float3(R.x, max(R.y, -0.2), R.z)), roughness) * shares.x + l.ambient * (kBlockerReflectance * shares.y);
    // falling water breaks the light's picture into many: it shines, it is no metal
    const float3 glint = lerp(l.glint, min(l.glint, 0.7 * (l.sun + l.punctual + l.ambient)), falling);
    float3 color = lerp(body * (1.0 - left), mirror, fresnel) + glint;
    color = lerp(color, falls, share) * gCamera.position.w;
#if JAGE_WATER_DEBUG
    float3 view_color;
    if (water_view_color(N, i.world_position, lerp(r.deep.rgb, r.foam.rgb, share), roughness, white_light(l, N, 0.0) * gCamera.position.w, view_color)) return float4(view_color, 1.0);
#endif
    uint flags = material_at(i.material).flags;
    color = mix_medium(color, i.view_depth, i.world_position, 1.0, false, flags);
    // what lies behind is the opaque copy, exposed and fogged already
    float3 clear = (1.0 - fresnel) * (1.0 - share) * left;
    if (clear.b > 0.002) color += clear * (scene_color_at(bent) - mix_medium(float3(0.0, 0.0, 0.0), i.view_depth, i.world_position, 1.0, false, flags));
    return float4(color, s.cover * clear_of_rock);
}

// ---- the foam on the pool ----
float4 shade_pool<let LOW : bool>(VSOut i) {
    FallRecord r = fall_record();
    float2 pixel = i.position.xy, screen = pixel / gCamera.viewport.xy;
    float front = front_at(screen), depth = abs(front);
    if (depth > 1e29 || scene_depth_at(screen) < depth - 0.05) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    float3 p = point_at(pixel, depth), from = p - r.landing.xyz;
    if (abs(from.y) > r.pool.y) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    float2 q = float2(dot(from, flat_across(r)), dot(from, flat_along(r)));
    float2 drift = float2(dot(r.drift.xy, r.drift.zw), dot(r.drift.xy, r.along.xy));
    Boil b = boil_at<LOW>(q, r.landing.w, r.water.x, r.water.y * max(r.edge.y - r.landing.y, 0.0), drift, float2(r.pool.x, r.carried.x), r.gains.x, uint(r.pool.z), gWater.water_clock, pixel_metres(depth));
    float cover = b.cover * (1.0 - smoothstep(0.6 * r.pool.y, r.pool.y, abs(from.y)));
    const float milk = b.milk * (1.0 - smoothstep(0.6 * r.pool.y, r.pool.y, abs(from.y))) * 0.62;
    if (cover <= 0.0 && milk <= 0.0 && b.ring <= 0.0) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    float3 tilt = flat_across(r) * b.slope.x + flat_along(r) * b.slope.y;
    float3 V = normalize(gCamera.position.xyz - p), N = normalize(float3(0.0, 1.0, 0.0) - tilt);
    bool below = front < 0.0;
    VSOut here = i;
    here.view_depth = depth;
    FallLight l = light_on<LOW>(water_at(p, N, float3(0.0, 1.0, 0.0), below ? -V : V, 0.4, i.inst_flags), here);
    // the cloud over it stands before its sun
    const float shaded = cloud_depth(from, flat_across(r), flat_along(r), r.landing.w, cloud_height(r.water.y * max(r.edge.y - r.landing.y, 0.0)), l.sun_direction) * r.gains.y;
    l.sun *= 0.35 + 0.65 * exp(-0.8 * shaded);
    float3 color = r.foam.rgb * (0.88 * b.white) * white_light(l, N, 0.25);
    float alpha = cover;
    if (below) { color *= 0.25 * exp(-float3(2.2, 0.8, 0.55) / max(r.scatter.w, 0.1)); alpha *= 0.7; }
    else if (!LOW) {
        // the white water in the pool's mirror, which the picture behind the water does not hold
        float3 slant = r.edge.xyz - r.landing.xyz, face = normalize(cross(flat_across(r), slant)), R = reflect(-V, normalize(lerp(float3(0.0, 1.0, 0.0), N, 0.4)));
        float facing = dot(R, face), t = abs(facing) > 1e-3 ? -dot(from, face) / facing : -1.0;
        float3 hit = from + R * t;
        float up = slant.y > 0.0 ? hit.y / slant.y : -1.0;
        float seen = t > 0.0 && up > 0.0 && up < 1.0 ? smoothstep(1.0, 0.7, up) * smoothstep(0.55, 0.42, abs(dot(hit, flat_across(r)) - up * dot(slant, flat_across(r))) / max(r.landing.w, 0.1)) : 0.0;
        float mirror = seen * (0.02 + 0.98 * pow(1.0 - saturate(dot(V, float3(0.0, 1.0, 0.0))), 5.0)) * 0.7 * (1.0 - cover) * smoothstep(0.0, 0.35, b.near);
        // a ring turns the sky's picture and the sun's glint
        float3 round_sky = reflect(-V, N);
        float rings = saturate(0.55 * length(b.slope) * b.ring) * (1.0 - cover);
        float3 shine = environment_reflection(float3(round_sky.x, abs(round_sky.y), round_sky.z), 0.12) * (0.02 + 0.98 * pow(1.0 - saturate(dot(N, V)), 5.0)) + l.glint;
        // bubbles below the surface throw the light back through the water over them
        const float pale = milk * (1.0 - cover);
        const float3 through = r.foam.rgb * exp(-float3(2.2, 0.8, 0.55) * 0.55) * 0.42 * white_light(l, float3(0.0, 1.0, 0.0), 0.3);
        alpha = cover + pale + mirror + rings;
        color = alpha > 1e-4 ? (color * (cover + 0.8 * mirror) + through * pale + shine * rings) / alpha : color;
        alpha = min(alpha, 1.0);
    }
    if (alpha < 0.004) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    color *= gCamera.position.w;
#if JAGE_WATER_DEBUG
    float3 view_color;
    if (water_view_color(N, p, r.foam.rgb, 0.4, white_light(l, N, 0.0) * gCamera.position.w, view_color)) return float4(view_color, cover);
#endif
    return float4(mix_medium(color, depth, p, 1.0, false, material_at(i.material).flags), alpha);
}

// ---- the spray and the mist ----
float4 shade_spray<let LOW : bool>(VSOut i) {
    FallRecord r = fall_record();
    const uint lit = asuint(r.carried.y), shaded = asuint(r.carried.z), sampler = asuint(r.carried.w);
    const uint kind = kind_of(i.at.w);
    const float behind = scene_depth_at(i.position.xy / gCamera.viewport.xy) - i.view_depth;
    const float clear = saturate(behind / max(0.6 * i.at.x, 0.05)) * lerp(1.0, smoothstep(-0.1, max(0.35, kind == kMist ? 1.1 * i.at.x : 0.0), i.world_position.y - r.landing.y), min(r.pool.w, 1.0));
    const float window = piece_window(i.way.xy);
    const float limit = 0.003 / max(1.0, i.weight);
    if (i.way.w * window * clear < limit || lit == 0u || shaded == 0u) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    // two pictures of the book and between them, each a page of the light from one half of the sides and one of the other
    float2 place = clamp(float2(0.5 + 0.5 * i.way.x, 0.5 - 0.5 * i.way.y), 0.012, 0.988);
    const float last = last_picture(i.at.w);
    float first = min(floor(i.way.z), last), later = min(first + 1.0, last), between = LOW ? 0.0 : saturate(i.way.z - first);
    const float2 size = float2(1.0, 1.0) / 8.0;
    const float level = clamp(log2(64.0 * pixel_metres(i.view_depth) / max(i.at.x, 0.01)), 0.0, 4.0);
    const float2 at_first = (float2(first - 8.0 * floor(first / 8.0), floor(first / 8.0)) + place) * size;
    float4 positive = sample_bindless_level(lit, sampler, at_first, level), negative = sample_bindless_level(shaded, sampler, at_first, level);
    if (!LOW) {
        const float2 at_later = (float2(later - 8.0 * floor(later / 8.0), floor(later / 8.0)) + place) * size;
        positive = lerp(positive, sample_bindless_level(lit, sampler, at_later, level), between);
        negative = lerp(negative, sample_bindless_level(shaded, sampler, at_later, level), between);
    }
    // nothing of the picture reaches its square's edge
    const float body = positive.a * window;
    float cover = i.way.w * body * clear;
    if (cover < limit) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    // without its drops thrown water is no more than its haze
    if (LOW) cover *= kind == kThrown ? 0.25 : 1.0;
    else cover *= piece_torn(i.way.xy, kind, floor(i.dense.x + 0.5), i.dense.y, body, pixel_metres(i.view_depth) / max(i.at.x, 0.01));
    cover = merged_cover(cover, i.weight);
    if (cover < 0.003) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    float3 V = normalize(gCamera.position.xyz - i.world_position);
#if JAGE_WATER_DEBUG
    float3 view_color;
    if (water_view_color(V, i.world_position, r.foam.rgb, 1.0, float3(1.0, 1.0, 1.0), view_color)) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
#endif
    FallLight l = light_on<true>(water_at(i.world_position, V, V, V, 1.0, i.inst_flags), i, kind == kMist);
    float3 right = normalize(gCamera.view[0].xyz), up = normalize(gCamera.view[1].xyz), before = normalize(gCamera.view[2].xyz);
    const float deep = kind == kMist ? i.normal.x : cloud_depth(i.world_position - r.landing.xyz, flat_across(r), flat_along(r), r.landing.w, cloud_height(r.water.y * max(r.edge.y - r.landing.y, 0.0)), l.sun_direction) * r.gains.y;
    const float ground = kind == kMist ? i.normal.y : exp(-0.5 * max(i.world_position.y - r.landing.y, 0.0) / max(cloud_height(r.water.y * max(r.edge.y - r.landing.y, 0.0)), 0.5));
    float3 color = r.foam.rgb * 0.92 * piece_light(positive.rgb, negative.rgb, right * i.at.y + up * i.at.z, up * i.at.y - right * i.at.z, before, l.sun_direction, V, l.sun, l.ambient + l.punctual, 0.45 * saturate(r.gains.x) * (l.ambient + 0.6 * l.sun * saturate(l.sun_direction.y)) * ground, deep);
    if (!LOW) color += l.sun * 0.035 * rainbow(l.sun_direction, V);
    return float4(mix_medium(color * gCamera.position.w, i.view_depth, i.world_position, 1.0, false, material_at(i.material).flags), cover);
}

// ---- the wet rock ----
// the way along the rock from one side of a pixel to the other; where one side is another rock, from the pixel on
float3 rock_way(float2 pixel, float2 aside, float depth, float3 p) {
    float2 size = gCamera.viewport.xy;
    float a = scene_depth_at((pixel - aside) / size), b = scene_depth_at((pixel + aside) / size);
    const bool here = abs(a - depth) < 1.2, there = abs(b - depth) < 1.2;
    if (!here && !there) return abs(a - depth) < abs(b - depth) ? p - point_at(pixel - aside, a) : point_at(pixel + aside, b) - p;
    return (there ? point_at(pixel + aside, b) : p) - (here ? point_at(pixel - aside, a) : p);
}
// the rock's plane over the breadth of a hand or two: the single faces of its mesh do not flash
float3 rock_plane(float2 pixel, float depth, float3 p) {
    float wide = clamp(floor(0.22 / pixel_metres(depth)), 1.0, 40.0);
    float3 n = cross(rock_way(pixel, float2(0.0, wide), depth, p), rock_way(pixel, float2(wide, 0.0), depth, p));
    return dot(n, n) > 0.0 ? normalize(n) : float3(0.0, 1.0, 0.0);
}
// light added, and how much the rock darkens
float4 shade_wet<let LOW : bool>(VSOut i) {
    FallRecord r = fall_record();
    float2 pixel = i.position.xy;
    float depth = scene_depth_at(pixel / gCamera.viewport.xy);
    if (depth >= gCamera.viewport.w * 0.999) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    float3 p = point_at(pixel, depth);
    float3 along = flat_along(r), across = float3(-along.z, 0.0, along.x), slant = r.edge.xyz - r.landing.xyz, from = p - r.landing.xyz;
    float up = saturate(from.y / max(slant.y, 0.1));
    float3 middle = r.landing.xyz + slant * up;
    // how far the rock stands from the water: beside it, before and behind it, over the edge
    float beside = max(abs(dot(p - middle, across)) - 0.5 * lerp(r.landing.w, r.edge.w, up), 0.0);
    float before = max(abs(dot(p - middle, along)) - 1.0, 0.0), over = max(from.y - slant.y, 0.0);
    float pixels = pixel_metres(depth);
    uint2 shift = uint2(uint(r.pool.z), 5u);
    // the patterns hang on the edge and the fall's own axes, so no origin moves them
    float3 at = p - r.edge.xyz;
    float side = dot(at, across);
    // the spray wets the rock wide up to a third of the height, what splashes off the water a narrow strip above
    float reach = max(r.pool.x * lerp(0.8, 0.16, smoothstep(0.12, 0.5, up)), 0.1);
    float behind = max(-dot(p - r.edge.xyz, along) - 0.4, 0.0) * smoothstep(-1.6, -0.5, p.y - r.edge.y);
    float d = length(float3(beside, 0.6 * before, 2.0 * over + 6.0 * behind)) / reach;
    if (d >= 1.35 || from.y <= -0.6) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    float n = foam_noise(float2(side + dot(at, along), at.y * 0.45) / 0.8, shift);
    n = lerp(n, kNoise, saturate(pixels / 0.6 - 0.3));
    float wet = saturate(r.gains.w) * smoothstep(1.0, 0.35, d + 0.7 * (n - 0.5)) * smoothstep(-0.6, 0.0, from.y);
    if (wet < 0.01) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
    float dark = 0.68 * wet;
    if (LOW) return float4(0.0, 0.0, 0.0, dark);
    float3 V = normalize(gCamera.position.xyz - p), plane = rock_plane(pixel, depth, p);
    if (dot(plane, V) < 0.0) plane = -plane;
    // water runs down it
    ClockCycles c = clock_cycles(gWater.water_clock, 1.7);
    float2 rill = float2(side / 0.16, c.fraction + at.y / 0.5);
    float shown = saturate(1.4 - pixels / 0.08);
    float tilt = shown > 0.0 ? (foam_noise(rill + float2(0.35, 0.0), uint2(9u, c.whole)) - foam_noise(rill - float2(0.35, 0.0), uint2(9u, c.whole))) * shown : 0.0;
    float3 N = normalize(plane + across * (0.35 * tilt));
    VSOut here = i;
    here.view_depth = depth;
    const float roughness = 0.42;
    FallLight l = light_on<false>(water_at(p, N, plane, V, roughness, i.inst_flags), here);
    // rough rock hides its own grazing mirror
    float fresnel = 0.02 + 0.22 * pow(1.0 - saturate(dot(N, V)), 5.0);
    float3 R = reflect(-V, N);
    // its grain breaks the sun's picture into sparks no wider than a finger: a soft sheen from far, never a white face
    const float grain = smoothstep(0.45, 0.95, foam_noise(float2(side, at.y) / 0.028, uint2(uint(r.pool.z), 11u)));
    const float spark = lerp(0.22, 0.10 + 0.9 * grain, saturate(1.3 - pixels / 0.02));
    const float2 shares = clipmap_reflection_visibility(l.sky, R, N, roughness);
    float3 shine = (environment_reflection(R, roughness) * shares.x + l.ambient * (kBlockerReflectance * shares.y)) * fresnel + min(l.glint, 0.5 * l.sun) * spark;
#if JAGE_WATER_DEBUG
    float3 view_color;
    if (water_view_color(N, p, r.foam.rgb, roughness, float3(0.0, 0.0, 0.0), view_color)) { discard; return float4(0.0, 0.0, 0.0, 0.0); }
#endif
    // the rock's own fog stays: the shine takes only its share of what comes through
    float3 fogged = mix_fog(shine * gCamera.position.w, depth, p) - mix_fog(float3(0.0, 0.0, 0.0), depth, p);
    return float4(max(fogged, 0.0) * wet, dark);
}

ForwardOut fall_out(VSOut i, float4 color, float depth) { return forward_shown_as(i.material, color, i.clip_now, i.clip_prev, depth); }

[shader("fragment")]
ForwardOut fsMain0(VSOut i) { return fall_out(i, shade_sheet<false>(i), i.view_depth); }
[shader("fragment")]
ForwardOut fsMain1(VSOut i) { return fall_out(i, shade_sheet<true>(i), i.view_depth); }
[shader("fragment")]
ForwardOut fsMain2(VSOut i) { return fall_out(i, shade_pool<false>(i), i.view_depth); }
[shader("fragment")]
ForwardOut fsMain3(VSOut i) { return fall_out(i, shade_pool<true>(i), i.view_depth); }
[shader("fragment")]
ForwardOut fsMain4(VSOut i) { return fall_out(i, shade_spray<false>(i), i.view_depth); }
[shader("fragment")]
ForwardOut fsMain5(VSOut i) { return fall_out(i, shade_spray<true>(i), i.view_depth); }
[shader("fragment")]
ForwardOut fsMain6(VSOut i) { return fall_out(i, shade_wet<false>(i), i.view_depth); }
[shader("fragment")]
ForwardOut fsMain7(VSOut i) { return fall_out(i, shade_wet<true>(i), i.view_depth); }
