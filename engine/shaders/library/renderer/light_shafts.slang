// The light shafts' volume (manual 38): per froxel column, the in-scatter the sun's shadows take from the air up to each slice.
import bindless;
import common;
import sky_clouds;
import cloud_ground;
import field_clouds;
#include "bindless_ops.slang"

[format("rgba16f")] RWTexture2D<float4> gShaftsOut;

struct ShaftsPush {
    float4 sun;     // xyz towards the light, w the shadow lookups per slice of a metre and more
    uint entry;     // the light's first shadow level in gShadows
    uint shadowed, map, side;
    float4 cover, slab;  // slab.z the field forms' seed, the layer's relief
    float2 window;  // the layer's weather map's corner in the drifted plan; the field forms' lean over their slab
    uint forms;     // the low half: 1 the sky's layer, map its weather map and then its visibility; 2 the clouds' shadow map; 3 to 5 the field form's
                    // layer, shell, volume. The high half: the share of the light under the deck the table holds as a beam, of 65535; the rest is even
    float open;     // the mean of the sunlight the clouds let through, over the whole deck
    uint4 rest_low, rest_middle, rest_high;  // the multiple scattering per unit of light over height (weather::RestCurve)
};
ConstantBuffer<ShaftsPush> gPush;

// the sky's layer over the land, positions in the world; ground.x the land's map, 0 without one
struct ShaftsLand { CloudLandBlock block; uint4 ground; };
ConstantBuffer<ShaftsLand> gLand;

uint shaft_form() { return gPush.forms & 0xffffu; }  // source: own, manual 38 "The clouds' form"

// that share for the air at `at` seen from `from`, metres of height (sky_tables.slang's beam_at)
// source: own, manual 38 "The air under the clouds"
float beam_at(float at, float from) {
    float2 over = saturate((float2(at, from) - gPush.slab.x) / max(gPush.slab.y, 1.0));
    return lerp(float(gPush.forms >> 16u) / 65535.0, 1.0, over.x * over.y);
}
static const float kEven = 0.0795775;  // 1 / 4 pi

static const uint kMaxLevels = 4u;

// the map spans 16 km, over 4000 m of height four times the camera's, 64 km at most
// source: own, manual 38 "Cloud shadows"
float map_width() { return 16000.0 * clamp(camera_altitude() / 4000.0, 1.0, 4.0); }

// The texels stay fixed in the world as the camera moves.
// source: own, manual 38 "Cloud shadows"
float2 cloud_centre(float2 slope) {
    float2 base = gCamera.position.xz + gCamera.world_origin.xz + slope * max(gPush.slab.x - camera_altitude(), 0.0);
    float step = map_width() / float(max(gPush.side, 1u));
    return floor(base / step + 0.5) * step;
}

// source: own, manual 38 "Cloud shadows"
float2 cloud_cover(float2 world) {
    if (gCamera.fog_zone_count == 0u) return gPush.cover.xy;
    CameraZones zones;
    return zone_cloud(zones, gPush.cover.xy, world - gCamera.world_origin.xz);
}

// the field form's optical depth towards the sun over a point of its base: its layer's, or eight steps up its slab
// source: own, manual 38 "The clouds' form"
float field_depth(float2 base, float2 slope, uint seed) {
    if (shaft_form() == 3u) {
        float2 cover = cloud_cover(base);
        return cover.x > 0.0 ? cloud_mask(cloud_fbm2(cloud_map_coords(base, gPush.cover.zw), seed, 5u, 5.0), cover.x) * cover.y * 14.0 : 0.0;
    }
    const uint steps = 8u;
    float dt = gPush.slab.y / (float(steps) * max(gPush.sun.y, 0.004)), depth = 0.0;
    for (uint j = 0u; j < steps; ++j) {
        float h = (float(j) + 0.5) / float(steps);
        float2 xz = base + slope * (h * gPush.slab.y);
        float2 cover = cloud_cover(xz);
        if (cover.x <= 0.0) continue;
        float3 p = float3(xz.x, gPush.slab.x + h * gPush.slab.y, xz.y);
        float d = shaft_form() == 5u ? cloud_density_volume(p, h, cover.x, cover.y, seed, gPush.cover.zw, 5.0, 1.0, gPush.window, 1e9)
                                   : cloud_density(p, h, cover.x, cover.y, seed, gPush.cover.zw, 5.0, 1.0, gPush.window);
        if (d > 0.002) depth += d * 0.03 * dt;
        if (depth > 6.0) break;
    }
    return depth;
}

struct ShaftLayerTexels : ILayerTexels {
    CloudLand land;
    float coverage, base;
    float2 world;  // from the window's plan to the world
    // source: own, manual 38 "The layer tier"
    float4 map(float2 uv, float2 plan) {
        float4 cell = sample_bindless_level(gPush.map, gCamera.fog_shafts_volume.y, uv, 0.0);
        if (gLand.ground.x == 0u || land.strength <= 0.0) return cell;
        float2 xz = plan + world, at = land_uv(gLand.block, xz);
        float4 ground = sample_bindless_level(gLand.ground.x, gCamera.fog_shafts_volume.y, at, 0.0), standing = sample_bindless_level(gLand.ground.x, gCamera.fog_shafts_volume.y, at + float2(0.5, 0.0), 0.0);
        return land_heap(gLand.block, land, cell, ground, standing, xz, coverage, base);
    }
    // without the relief its means
    float4 relief(float2 tile, float level) { return gPush.slab.z > 0.5 ? sample_bindless_level(uint(gPush.slab.z), gCamera.fog_shafts_volume.y, frac(tile), level) : float4(0.67, 0.5, 0.5, 0.65); }  // source: own, manual 38 "The layer tier"
};
// what a plane of the sky's layer lets through towards the sun, over the point `base` of the shafts' own
// source: own, manual 38 "The clouds' form"
float plane_visibility(float2 base, float2 slope, float3 sun, uint layer) {
    float plane = layer == 0u ? gLand.block.own.z : gLand.block.second.w;
    // from the plane back to the camera's height along the light, then on as the sky's ray goes
    LayerRay ray = layer_ray(sun, max(plane - camera_altitude(), 0.5 * plane));
    float2 place = base + slope * (plane - gPush.slab.x - ray.rise) + ray.ahead * ray.run;
    float3 cover = float3(gPush.cover.xy, gLand.block.own.x), land = float3(gLand.block.own.y, gLand.block.sky.xy);
    if (gCamera.fog_zone_count != 0u) {
        CameraZones zones;
        cover = zone_cloud_land(zones, cover, place - gCamera.world_origin.xz, land);
    }
    ShaftLayerTexels texels;
    texels.land = land_plane(gLand.block, layer, land, cover.z);
    if (layer != 0u) cover.xy = gLand.block.second.xy;
    if (cover.x <= 0.0) return 1.0;
    if (gPush.map == 0u) return 1.0 - cover.x * (1.0 - exp(-14.0 * cover.y));
    texels.coverage = cover.x;
    texels.base = layer == 0u ? land.x : gLand.block.own.w;
    texels.world = gPush.window - gPush.cover.zw;
    if (layer != 0u) texels.world -= kSecondAside;
    LayerOutline o = layer_outline(texels, ray, place - texels.world, gPush.window, cover.x, 0.0);
    return 1.0 - lerp(o.hides * saturate(0.6 + cover.y), 1.0, o.closed);
}
// the sunlight the heaps of the sky's cloud layer let through, or the field form's clouds; the volumetric clouds draw a map of their own
// source: own, manual 38 "Cloud shadows"
[shader("compute")]
[numthreads(8, 8, 1)]
void csJageCloudVisibility(uint3 id : SV_DispatchThreadID) {
    float3 sun = gPush.sun.xyz;
    float2 slope = sun.xz / max(sun.y, 0.004);
    float2 base = cloud_centre(slope) + ((float2(id.xy) + 0.5) / float(gPush.side) - 0.5) * map_width();
    if (shaft_form() >= 3u) {
        gShaftsOut[id.xy] = float4(exp(-field_depth(base, slope, uint(gPush.slab.z))), 0.0, 0.0, 1.0);
        return;
    }
    float light = plane_visibility(base, slope, sun, 0u);
    if (gLand.block.second.x > 0.0) light *= plane_visibility(base, slope, sun, 1u);
    gShaftsOut[id.xy] = float4(light, 0.0, 0.0, 1.0);
}

// source: own, manual 15 "Floor forms and float target fallbacks"
float stored_depth(float2 at) {
    float4 c = sample_bindless_level(gCamera.shadow_atlas, gCamera.shadow_sampler, at, 0.0);
#ifdef JAGE_SHADOW_PACKED
    return dot(c.rgb, float3(16711680.0, 65280.0, 255.0)) / 16777215.0;
#else
    return c.r;
#endif
}

// one shadow level at a point: 1 lit, 0 shadowed, the receiver `lift` metres towards the light
// source: own, manual 38 "Light shafts"
float level_lit(ShadowData sd, float3 position, float3 l, float lift) {
    float3 p = position - sd.sphere.xyz + l * max(sd.params.x, lift);
    float4 clip = mul(sd.view_projection, float4(p, 1.0));
    if (clip.w <= 0.0) return 1.0;
    float3 ndc = clip.xyz / clip.w;
    float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    if (any(uv < 0.0) || any(uv > 1.0) || ndc.z > 1.0) return 1.0;
    float half_texel = 0.5 / gCamera.shadow_params.x;
    float2 at = clamp(sd.rect.xy + uv * sd.rect.z, sd.rect.xy + half_texel, sd.rect.xy + sd.rect.z - half_texel);
    float stored = stored_depth(at);
    // a level's moving tile, half the atlas below its static one
    if (sd.params.z < -0.5) stored = min(stored, stored_depth(at + float2(0.0, 0.5)));
    return ndc.z <= stored ? 1.0 : 0.0;
}

// source: own, manual 38 "Light shafts"
float3 view_ray(float2 clip) {
    float4x4 p = gCamera.projection;
    float3 ahead = float3((clip.x + p[0][2]) / p[0][0], (clip.y + p[1][2]) / p[1][1], -1.0);
    return normalize(mul(ahead, (float3x3)gCamera.view));
}

// the multiple scattering per unit of light at a point of the curve
// source: own, manual 38 "Light shafts"
float3 rest_point(uint i) {
    float3 v;
    for (uint c = 0u; c < 3u; ++c) {
        uint place = i * 3u + c, at = place >> 1u;
        uint word = at < 4u ? gPush.rest_low[at] : at < 8u ? gPush.rest_middle[at - 4u] : gPush.rest_high[at - 8u];
        v[c] = float((place & 1u) == 0u ? word & 0xFFFFu : word >> 16u);
    }
    return exp2(v * (24.0 / 65535.0) - 24.0);
}

// the parts of the table's light towards dir that the sun scatters once
struct GlowParts {
    float3 under;     // under the cloud base, as the table holds it
    float3 straight;  // the same all of it from the sun's direction
    float3 veil;      // the same as the clouds scatter it on
    float3 over;      // over the base
};
// source: henyey1941, own, manual 38 "Light shafts"
GlowParts glow_parts(float3 dir, float y0, float rayleigh, float mie) {
    // a cloud widens the sun's light to a broad lobe: a veil towards the hidden sun, no aureole; a closed deck spreads it evenly
    float g = 0.7 * gCamera.fog_sun_share.z, veil = 0.0795775 * (1.0 - g * g) / pow(max(1.0 + g * g - 2.0 * g * dot(dir, gPush.sun.xyz), 1e-4), 1.5);
    float2 heights = gCamera.fog_heights.xy, layer = gCamera.fog_layer.xy;
    float base = gPush.slab.x, top = base + max(gPush.slab.y, 1.0), sun_y = max(gPush.sun.y, 0.004);
    float end = dir.y < -1e-4 ? max(y0, 0.0) / -dir.y : 60000.0;
    // points a square root of a metre; the last two stand further apart for a high camera
    float scale = asfloat(gPush.rest_high.w), last = float(gPush.rest_high.z >> 16u) / 65535.0;
    float3 rest[7];
    for (uint j = 0u; j < 7u; ++j) rest[j] = rest_point(j);
    bool from_above = y0 > base && dir.y < -1e-4;
    float t0 = 0.0;
    float3 before = float3(1.0, 1.0, 1.0), all = float3(1e-9, 1e-9, 1e-9);
    GlowParts parts = (GlowParts)0;
    for (uint k = 0u; k < 10u && t0 < end; ++k) {
        // short steps at the camera, for a ray down from above the clouds at its end, where the haze is
        float t1 = from_above ? (k == 9u ? end : max(end - 60.0 * exp(0.77 * float(8u - min(k, 8u))), 0.0)) : min(60.0 * exp(0.77 * float(k)), end);
        if (t1 <= t0) continue;
        float3 after = aerial_transmittance(y0, dir.y, t1, gCamera.fog_air, heights, layer), w = max(before - after, float3(0.0, 0.0, 0.0));
        float h0 = max(y0 + dir.y * t0, 0.0), h1 = max(y0 + dir.y * t1, 0.0), h = 0.5 * (h0 + h1);
        // the share of the step under the base: a step the base cuts belongs to both parts
        float below = abs(h1 - h0) > 1e-3 ? saturate((base - min(h0, h1)) / abs(h1 - h0)) : (h < base ? 1.0 : 0.0);
        float3 r = gCamera.fog_air.rgb * exp(-h / heights.x);
        float m = gCamera.fog_air.a * exp(-h / heights.y) + (layer.x > 0.0 ? layer.x * exp(-h / layer.y) : 0.0);
        float high = lerp(gPush.slab.w, 1.0, saturate((max(h0, h1) - base) / (2.0 * (top - base))));
        float light = lerp(high, gPush.slab.w, below);
        float3 once = w * aerial_column(h, sun_y, gCamera.fog_air, heights, layer) / max(r + m, float3(1e-9, 1e-9, 1e-9));
        float row = scale * sqrt(h), at = min(row > 4.0 ? 4.0 + (row - 4.0) * last : row, 6.0);
        uint low = min(uint(at), 5u);
        float3 psi = lerp(rest[low], rest[low + 1u], at - float(low));
        float beam = beam_at(h, y0);
        float3 straight = once * (r * rayleigh + m * mie), glow = lerp(once * (r + m) * kEven, straight, beam);
        parts.under += glow * (gPush.slab.w * below);
        parts.straight += straight * (gPush.slab.w * below);
        parts.veil += once * (r + m) * (lerp(kEven, veil, beam) * gPush.slab.w * below);
        parts.over += glow * (high * (1.0 - below));
        all += glow * light + w * light * psi;
        t0 = t1;
        before = after;
    }
    parts.under /= all;
    parts.straight /= all;
    parts.veil /= all;
    parts.over /= all;
    return parts;
}

// source: wolfe2022
float interleaved_gradient(float2 pixel) { return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715)))); }

// source: suzuki2023, own, manual 38 "Light shafts"
[shader("compute")]
[numthreads(8, 8, 1)]
void csShafts(uint3 id : SV_DispatchThreadID) {
    uint2 size = uint2(gCamera.fog_shafts_grid.xy);
    if (id.x >= size.x || id.y >= size.y) return;
    uint slices = min(uint(gCamera.fog_shafts.x), 256u);
    const uint across = 8u;
    float2 uv = (float2(id.xy) + 0.5) / float2(size);
    float3 dir = view_ray(float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0));
    float3 cam = gCamera.position.xyz, sun = gPush.sun.xyz;
    float y0 = camera_altitude();
    // the light's first order share of the in-scatter towards dir: Rayleigh's and the aerosol's phases over the isotropic rest
    float mu = dot(dir, sun), g = gCamera.fog_sun_share.z;
    float rayleigh = 0.0596831 * (1.0 + mu * mu);
    float mie = 0.1193662 * (1.0 - g * g) * (1.0 + mu * mu) / ((2.0 + g * g) * pow(max(1.0 + g * g - 2.0 * g * mu, 1e-4), 1.5));
    float first = gCamera.fog_sun_share.x * rayleigh + gCamera.fog_sun_share.y * mie;
    float share = first / (first + 1.0);
    // The fog's table holds the deck's mean light, all of it from the sun's direction: the share the clouds scatter down comes from a broad lobe.
    float mean = max(max(gPush.slab.w, 0.05), gPush.open);
    GlowParts parts = (GlowParts)0;
    if (gPush.side != 0u) parts = glow_parts(dir, y0, rayleigh, mie);
    float under = min(share, parts.under.g);  // what the scene's own shadows can take of it
    float3 scattered = parts.veil * ((mean - gPush.open) / mean);
    float low_sun = smoothstep(0.004, 0.12, sun.y);
    uint levels = 0u, index = 0u;
    ShadowData level = (ShadowData)0;
    if (gPush.shadowed != 0u) {
        level = shadow_record(gPush.entry);
        levels = min(uint(level.params.w), kMaxLevels);
    }
    float strength = level.forward.w;
    float2 slope = sun.xz / max(sun.y, 0.004);
    float2 centre = cam.xz + gCamera.world_origin.xz + slope * (gPush.slab.x - y0);
    float2 start = 0.5 + (centre - cloud_centre(slope)) / map_width();
    float2 step_uv = (dir.xz - slope * dir.y) / map_width();
    uint taps = clamp(uint(gPush.sun.w), 1u, 16u);
    float jitter = interleaved_gradient(float2(id.xy) + 0.5);
    float ratio = exp(1.0 / (gCamera.fog_shafts.z * float(slices)));
    float t0 = gCamera.fog_shafts.y, before = aerial_transmittance(y0, dir.y, t0, gCamera.fog_air, gCamera.fog_heights.xy, gCamera.fog_layer.xy).g;
    float3 shade = float3(0.0, 0.0, 0.0);
    float3 cloud = float3(0.0, 0.0, 0.0);  // what the clouds take from the table's light
    for (uint k = 0u; k < slices; ++k) {
        float t1 = t0 * ratio, dark = 0.0;
        float after = aerial_transmittance(y0, dir.y, t1, gCamera.fog_air, gCamera.fog_heights.xy, gCamera.fog_layer.xy).g;
        float lost = max(before - after, 0.0);
        // a slice of clear air takes no lookup: all of those together change the light by less than half a step of 255
        uint count = levels == 0u || lost < 0.0003 || t0 > gCamera.shadow_level_ends.w ? 0u : t1 - t0 < 1.0 ? 1u : taps;
        for (uint j = 0u; j < count; ++j) {
            float t = lerp(t0, t1, (float(j) + jitter) / float(count));
            float3 p = cam + dir * t;
            // Each level surrounds the eye. A ray leaves its sphere only once.
            float3 d = p - level.sphere.xyz;
            while (index < levels && dot(d, d) >= level.sphere.w) {
                if (++index == levels) break;
                level = shadow_record(gPush.entry + index);
                d = p - level.sphere.xyz;
            }
            float v = index < levels ? level_lit(level, p, sun, t1 - t0) : 1.0;
            float fade = saturate(t * t * gCamera.shadow_fade_scale + gCamera.shadow_fade_bias);
            dark += (1.0 - v) * strength * (1.0 - fade);
        }
        dark /= float(max(count, 1u));
        // two adjacent slices share one sample of the cloud map, at the boundary between them
        if (gPush.side != 0u && (k & 1u) == 0u) {
            float there = dir.y < 0.0 ? min(t1, max(y0, 0.0) / max(-dir.y, 1e-6)) : t1;
            float2 at = start + step_uv * there;
            float2 edge = abs(at - 0.5);
            float height = y0 + dir.y * there - gPush.slab.x, weight, through;
#if !JAGE_BINDLESS_SLOTS
            if (shaft_form() == 2u) {
                weight = saturate(1.0 - height / max(gPush.slab.y, 1.0));
                float3 p = float3(cam.x + dir.x * there, y0 + dir.y * there, cam.z + dir.z * there);
                // the beam's own loss: the map's depth is what the clouds' light march takes, a share of it
                through = exp(-cloud_optical_depth(gPush.map, gCamera.fog_shafts_volume.y, gCamera.cloud_shadow_map, gCamera.cloud_shadow_sun.xyz, gCamera.cloud_shadow_shell, p) / kCloudLightShare);
                if (cloud_map_fades())
                    through = lerp(exp(-cloud_optical_depth(cloud_last_map(), gCamera.fog_shafts_volume.y, cloud_last_at(), gCamera.cloud_shadow_sun.xyz, gCamera.cloud_shadow_shell, p) / kCloudLightShare), through, cloud_new_share());
            } else
#endif
            {
                bool layer = shaft_form() == 1u || shaft_form() == 3u;
                weight = saturate(10.0 - 20.0 * max(edge.x, edge.y)) * (layer ? (height < 0.0 ? 1.0 : 0.0) : saturate(1.0 - height / max(gPush.slab.y, 1.0)));
                through = sample_bindless_level(gPush.map, gCamera.fog_shafts_volume.y, at, 0.0).r;
            }
            under = min(share, lerp(parts.under.g, parts.straight.g * through / mean, weight * low_sun));
            // over the deck the table's air stands in full sun: a cloud before it hides that glow
            cloud = (parts.under - parts.straight * (through / mean) - scattered + parts.over * (1.0 - through)) * weight * low_sun;
        }
        shade += lost * (cloud + dark * (gPush.side != 0u ? under : share));
        before = after;
        gShaftsOut[uint2(k % across, k / across) * size + id.xy] = float4(shade, 1.0);
        t0 = t1;
    }
}

// The scene shadows' jitter evens out over nine neighbouring columns: their mean, slice by slice, from four filtered reads.
// source: own, manual 38 "Light shafts"
[shader("compute")]
[numthreads(8, 8, 1)]
void csShaftsSmooth(uint3 id : SV_DispatchThreadID) {
    float2 size = gCamera.fog_shafts_grid.xy, atlas = size * gCamera.fog_shafts_grid.zw;
    if (any(float2(id.xy) >= atlas)) return;
    float2 at = float2(id.xy) + 0.5, tile = floor(at / size) * size, low = tile + 0.5, high = tile + size - 0.5;
    const float offset = 2.0 / 3.0;
    float3 sum = float3(0.0, 0.0, 0.0);
    for (uint i = 0u; i < 4u; ++i) {
        float2 side = float2((i & 1u) == 0u ? -offset : offset, i < 2u ? -offset : offset);
        sum += sample_bindless_level(gPush.map, gCamera.fog_shafts_volume.y, clamp(at + side, low, high) / atlas, 0.0).rgb;
    }
    gShaftsOut[id.xy] = float4(0.25 * sum, 1.0);
}
