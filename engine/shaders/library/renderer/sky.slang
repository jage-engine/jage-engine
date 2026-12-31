// The sky per view direction: textured skies and the physical sky (docs/manual/15-renderer.md, "Environment").
module sky;
import bindless;
import sky_clouds;
import aerial;
import weather_zone;
import cloud_ground;
import rain_clouds;
#include "bindless_ops.slang"

public struct SkyParams {
    public float4 tint;            // rgb times the sky's radiance; kind 0: the clear colour
    public float4 ground;          // physical: rgb the ground albedo, w the air's depth over the cloud layer by the clouds' mean sunlight (layer_air)
    public float4 sun_direction;   // xyz towards the sun (JAGE world), w 1 when there is one
    public float4 sun_irradiance;  // rgb the sun's irradiance at the ground in display units; physical: the cloud layer's light, w the air's extinction per metre under it, below 0 when the light is the moon's
    public float4 render_origin;   // physical: what physical[1]'s camera is relative to; w the low tier's map: 1 / its scale
    public float4 shape;           // panorama: the left eye's frame (corner uv, size); physical: star axis, hour angle
    public float4 factors;         // x exposure, y degrees the content turns about +y (-z towards +x), z and w the low tier's map size
    public uint4 info;             // x kind (sky_params in environment.cpp), y flags, z seed, w panorama layout; physical: the moon face's width in texels
    public uint4 textures0;        // faces +x, -x, +y, -y; one texture: x
    public uint4 textures1;        // faces +z, -z; physical: x the moon's face, y the land's map (cloud_land), z the bake's sky deck, w the low tier's map
    public uint4 samplers0;        // each texture's bindless sampler
    public uint4 samplers1;
    public float4 physical[10];    // the physical sky's table, clouds, moon, fog layer, sun disc and night (manual 38)
    public float4 cloud_map;       // physical: xy the weather map's corner in the drifted plan, z the volumetric clouds' share while they fade in over the layer (0: none do), w 1 with the map (textures0.z), 2 the field form without one
    public CloudLandBlock cloud_land;  // physical: the land under the layer (its map textures1.y) and the second layer, absolute
    public float4 rain[4];         // physical: RainField's rows for positions relative to the render origin; the rain that falls all over, the most cover, the highest base it comes from, the rain between the showers
};

static const float kPi = 3.14159265;
static const uint kSkyClear = 0u, kSkyPhysical = 1u, kSkyCube = 2u, kSkyFaces = 3u, kSkyPanorama = 4u;
public static const uint kSkySunDisc = 1u, kSkyCloudLayer = 2u, kSkyHalf = 4u, kSkyMirrorBack = 8u, kSkyMap = 16u, kSkyNight = 32u, kSkyMilkyWay = 64u, kSkyCirrusVolume = 128u, kSkyCloudsOff = 256u, kSkyLayerPixels = 512u, kSkyMoonFace = 1024u;
static const uint kSkyLatLong = 0u, kSkyStripAcross = 1u, kSkyStripDown = 2u, kSkyCrossAcross = 3u, kSkyCrossDown = 4u;

// a view direction with its screen derivatives: the textured skies pick their mip from them, the stars their pixel
public struct SkyRay {
    public float3 dir;
    public float3 dx;
    public float3 dy;
};
// source: own, manual 38 "The physical sky"
public SkyRay sky_ray(float3 dir) { SkyRay r; r.dir = dir; r.dx = float3(0.0, 0.0, 0.0); r.dy = float3(0.0, 0.0, 0.0); return r; }

// the world's direction in the content's frame: the content turned by factors.y about +y, -z towards +x
// source: own, manual 15 "Sky textures"
float3 content_frame(SkyParams p, float3 d) {
    float a = p.factors.y * (kPi / 180.0);
    float s = sin(a), c = cos(a);
    return float3(c * d.x + s * d.z, d.y, c * d.z - s * d.x);
}

// JAGE's world is right-handed and the graphics APIs' cube convention left-handed: a cube reads with z negated
// source: own, manual 15 "Sky textures"
float3 cube_frame(float3 d) { return float3(d.x, d.y, -d.z); }

// source: own, manual 15 "Sky textures"
float3 cube_sky(SkyParams p, SkyRay r) {
    if (p.textures0.x == 0u) return float3(0.0, 0.0, 0.0);
    return bindless_cube_sample_grad(p.textures0.x, p.samplers0.x, cube_frame(r.dir), cube_frame(r.dx), cube_frame(r.dy)).rgb;
}

// a point on a cube face: the face, its image coordinates (v down) and their derivatives
struct FacePoint {
    uint face;
    float2 uv;
    float2 dx;
    float2 dy;
};
// right and down on the face's image over the major axis: uv = 0.5 + 0.5 a / m, its derivative by the quotient rule
// Quotient rule for projected coordinates (source: own, manual 15 "Sky textures")
FacePoint face_point(uint face, float2 a, float2 adx, float2 ady, float m, float mdx, float mdy) {
    FacePoint f;
    f.face = face;
    f.uv = 0.5 + 0.5 * a / m;
    f.dx = 0.5 * (adx * m - a * mdx) / (m * m);
    f.dy = 0.5 * (ady * m - a * mdy) / (m * m);
    return f;
}
// JAGE's six faces, named by their axes: each seen from inside upright and unmirrored, +y and -y unfolded from the -z face's
// top and bottom edges (the up face's top lies towards +z, the down face's towards -z)
FacePoint sky_face(SkyRay r) {
    // source: own, manual 15 "Sky textures"
    float3 d = r.dir, a = abs(d);
    if (a.x >= a.y && a.x >= a.z) {
        float s = d.x > 0.0 ? 1.0 : -1.0;
        return face_point(d.x > 0.0 ? 0u : 1u, float2(s * d.z, -d.y), float2(s * r.dx.z, -r.dx.y), float2(s * r.dy.z, -r.dy.y), a.x, s * r.dx.x, s * r.dy.x);
    }
    if (a.y >= a.z) {
        float s = d.y > 0.0 ? 1.0 : -1.0;
        return face_point(d.y > 0.0 ? 2u : 3u, float2(d.x, -s * d.z), float2(r.dx.x, -s * r.dx.z), float2(r.dy.x, -s * r.dy.z), a.y, s * r.dx.y, s * r.dy.y);
    }
    float s = d.z > 0.0 ? 1.0 : -1.0;
    return face_point(d.z > 0.0 ? 4u : 5u, float2(-s * d.x, -d.y), float2(-s * r.dx.x, -r.dx.y), float2(-s * r.dy.x, -r.dy.y), a.z, s * r.dx.z, s * r.dy.z);
}

// source: own, manual 15 "Sky textures"
float3 face_texel(uint texture, uint sampler, FacePoint f) {
    return texture != 0u ? sample_bindless_grad(texture, sampler, f.uv, f.dx, f.dy).rgb : float3(0.0, 0.0, 0.0);
}
// each face in its own branch, so every sample's texture index is the draw's
// source: own, manual 15 "Sky textures"
float3 faces_sky(SkyParams p, SkyRay r) {
    FacePoint f = sky_face(r);
#if JAGE_SLOT_SEPARATE
    // WGSL takes a texture a pixel chose, its gradients are given: one slot ladder for the six (manual 07, "Pass textures")
    uint4 faces = f.face < 4u ? p.textures0 : p.textures1, samplers = f.face < 4u ? p.samplers0 : p.samplers1;
    return face_texel(faces[f.face & 3u], samplers[f.face & 3u], f);
#else
    if (f.face == 0u) return face_texel(p.textures0.x, p.samplers0.x, f);
    if (f.face == 1u) return face_texel(p.textures0.y, p.samplers0.y, f);
    if (f.face == 2u) return face_texel(p.textures0.z, p.samplers0.z, f);
    if (f.face == 3u) return face_texel(p.textures0.w, p.samplers0.w, f);
    if (f.face == 4u) return face_texel(p.textures1.x, p.samplers1.x, f);
    return face_texel(p.textures1.y, p.samplers1.y, f);
#endif
}

static const float2 kCross[6] = { float2(2.0, 1.0), float2(0.0, 1.0), float2(1.0, 0.0), float2(1.0, 2.0), float2(1.0, 1.0), float2(3.0, 1.0) };
// a cube face's place in a six-frame net: column and row of its cell, the cell grid and the quarter turns of its image
// (the graphics APIs' face order +x, -x, +y, -y, +z, -z and face coordinates; the down cross turns its -z face over)
float4 net_cell(uint layout, uint face) {
    // source: own, manual 15 "Sky textures"
    if (layout == kSkyStripAcross) return float4(float(face), 0.0, 6.0, 1.0);
    if (layout == kSkyStripDown) return float4(0.0, float(face), 1.0, 6.0);
    if (layout == kSkyCrossAcross) return float4(kCross[face], 4.0, 3.0);
    if (face == 5u) return float4(1.0, 3.0, 3.0, 4.0);
    return float4(kCross[face], 3.0, 4.0);
}
// the graphics APIs' face selection and coordinates in the cube frame (the cube convention's face table)
// source: vulkan-spec, own, manual 15 "Sky textures"
FacePoint api_face(SkyRay r) {
    float3 d = cube_frame(r.dir), dx = cube_frame(r.dx), dy = cube_frame(r.dy), a = abs(d);
    if (a.x >= a.y && a.x >= a.z) {
        float s = d.x > 0.0 ? 1.0 : -1.0;
        return face_point(d.x > 0.0 ? 0u : 1u, float2(-s * d.z, -d.y), float2(-s * dx.z, -dx.y), float2(-s * dy.z, -dy.y), a.x, s * dx.x, s * dy.x);
    }
    if (a.y >= a.z) {
        float s = d.y > 0.0 ? 1.0 : -1.0;
        return face_point(d.y > 0.0 ? 2u : 3u, float2(d.x, s * d.z), float2(dx.x, s * dx.z), float2(dy.x, s * dy.z), a.y, s * dx.y, s * dy.y);
    }
    float s = d.z > 0.0 ? 1.0 : -1.0;
    return face_point(d.z > 0.0 ? 4u : 5u, float2(s * d.x, -d.y), float2(s * dx.x, -dx.y), float2(s * dy.x, -dy.y), a.z, s * dx.z, s * dy.z);
}

// latitude-longitude: the longitude 0 at -z growing towards +x across u, the latitude from +y down v; a half image spans the
// longitudes within 90 degrees of -z, and behind it shows black or the front mirrored at the plane of the side directions
bool lat_long(SkyParams p, SkyRay r, out float2 uv, out float2 gx, out float2 gy) {
    // source: own, manual 15 "Sky textures"
    float3 d = r.dir;
    float h2 = max(d.x * d.x + d.z * d.z, 1e-12);
    float lon = atan2(d.x, -d.z);
    float2 glon = float2(d.x * r.dx.z - d.z * r.dx.x, d.x * r.dy.z - d.z * r.dy.x) / h2;
    float2 glat = float2(-r.dx.y, -r.dy.y) / (sqrt(h2) * kPi);
    bool half_image = (p.info.y & kSkyHalf) != 0u;
    float span = half_image ? kPi : 2.0 * kPi;
    if (half_image && abs(lon) > 0.5 * kPi) {
        if ((p.info.y & kSkyMirrorBack) == 0u) { uv = float2(0.0, 0.0); gx = float2(0.0, 0.0); gy = float2(0.0, 0.0); return false; }
        lon = (lon > 0.0 ? kPi : -kPi) - lon;
        glon = -glon;
    }
    uv = float2(0.5 + lon / span, acos(clamp(d.y, -1.0, 1.0)) / kPi);
    gx = float2(glon.x / span, glat.x);
    gy = float2(glon.y / span, glat.y);
    return true;
}

// source: own, manual 15 "Sky textures"
float3 panorama_sky(SkyParams p, SkyRay r) {
    if (p.textures0.x == 0u) return float3(0.0, 0.0, 0.0);
    float2 uv, gx, gy;
    if (p.info.w == kSkyLatLong) {
        if (!lat_long(p, r, uv, gx, gy)) return float3(0.0, 0.0, 0.0);
    } else {
        FacePoint f = api_face(r);
        float4 cell = net_cell(p.info.w, f.face);
        float2 local = f.uv, ldx = f.dx, ldy = f.dy;
        if (p.info.w == kSkyCrossDown && f.face == 5u) { local = 1.0 - local; ldx = -ldx; ldy = -ldy; }
        uv = (cell.xy + local) / cell.zw;
        gx = ldx / cell.zw;
        gy = ldy / cell.zw;
    }
    // the left eye's frame of a stereo image
    uv = p.shape.xy + uv * p.shape.zw;
    return sample_bindless_grad(p.textures0.x, p.samplers0.x, uv, gx * p.shape.zw, gy * p.shape.zw).rgb;
}

// the cube, the six faces or the panorama towards r.dir, times the tint and the exposure
// source: own, manual 15 "Sky textures"
float3 textured_sky(SkyParams p, SkyRay r) {
    SkyRay c;
    c.dir = content_frame(p, r.dir);
    c.dx = content_frame(p, r.dx);
    c.dy = content_frame(p, r.dy);
    float3 texel;
    if (p.info.x == kSkyCube) texel = cube_sky(p, c);
    else if (p.info.x == kSkyFaces) texel = faces_sky(p, c);
    else texel = panorama_sky(p, c);
    return texel * p.tint.rgb * p.factors.x;
}

// JAGE/PhysicalSky after Hillaire 2020 (manual 38): the sky-view table in display units, the sun, the moon, the stars and the cloud layer.
// The params' meaning is in the manual's table of the sky's shader parameters.
static const float kPhysicalMaxRadiance = 60000.0;  // below the half float range: the disc survives MSAA and the bake's averages

// source: hillaire2020, own, manual 38 "The physical sky"
float3 physical_table(SkyParams p, float3 dir) {
    return sample_bindless_level(p.textures0.x, p.samplers0.x, sky_table_uv(dir, p.physical[0].xyz, p.physical[0].w), 0.0).rgb * p.tint.rgb * p.factors.x;
}

// source: w3c2018
float luminance_of(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// 1 - cos without its cancellation at small angles: of an angle, and between two unit vectors
// Half angle and squared chord identities (source: own, manual 38 "The physical sky")
float versine(float angle) { float s = sin(0.5 * angle); return 2.0 * s * s; }
// Half angle and squared chord identities (source: own, manual 38 "The physical sky")
float versine_between(float3 a, float3 b) { float3 d = a - b; return 0.5 * dot(d, d); }

// a sun or moon disc: its irradiance spread over the solid angle, with the limb darkened and a pixel of soft edge
// source: howarth2011, own, manual 38 "The physical sky"
float3 sky_disc(float3 dir, float3 axis, float angular_radius, float3 irradiance) {
    float v_r = versine(angular_radius);
    float v = versine_between(dir, axis);
    float soft = 1.0 - smoothstep(versine(angular_radius * 0.94), versine(angular_radius * 1.08), v);
    if (soft <= 0.0) return float3(0.0, 0.0, 0.0);
    float x2 = saturate(v / max(v_r, 1e-12));
    float mu = sqrt(saturate(1.0 - x2));
    float limb = (1.0 - 0.6 * (1.0 - mu)) / 0.8;
    float omega = 2.0 * kPi * max(v_r, 1e-12);
    return min(irradiance * (kPi / omega) * limb * soft, float3(kPhysicalMaxRadiance, kPhysicalMaxRadiance, kPhysicalMaxRadiance));
}

// value noise of the moon's maria
// source: xxhash-spec, gonzalez2015, own, manual 38 "The night sky"
float sky_noise(float2 x, uint seed) {
    int2 i = int2(floor(x));
    float2 f = frac(x);
    f = f * f * (3.0 - 2.0 * f);
    uint y0 = hash_u32(uint(i.y) * 0x85ebca77u + seed), y1 = hash_u32(uint(i.y + 1) * 0x85ebca77u + seed);
    float a = hash_unit(uint(i.x) * 0x9e3779b1u + y0), b = hash_unit(uint(i.x + 1) * 0x9e3779b1u + y0);
    float c = hash_unit(uint(i.x) * 0x9e3779b1u + y1), d = hash_unit(uint(i.x + 1) * 0x9e3779b1u + y1);
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}
// the moon across its disc over its mean: Lommel-Seeliger towards the sun, the earthshine, the maria or the Sky's face (manual 38)
// source: jensen2001, own, manual 38 "The night sky"
float3 moon_shape(SkyParams p, float3 dir, float3 axis, float x2, float span) {
    float3 side = dir - axis * dot(dir, axis);
    float len = length(side);
    float3 lateral = len > 1e-9 ? side / len : float3(0.0, 0.0, 0.0);
    x2 = min(x2, 0.9975);  // at the limb the law is 0 over 0: the light just inside holds
    float mu = sqrt(saturate(1.0 - x2));
    float3 n = lateral * sqrt(x2) - axis * mu;
    float mu0 = dot(n, normalize(p.sun_direction.xyz));
    float lit = mu0 > 0.0 ? mu0 / (mu0 + mu) * p.physical[6].z : 0.0;
    // the disc's own frame: up towards the celestial pole, so the maria turn with the sky and never flip at the zenith
    float3 pole = normalize(p.shape.xyz);
    float3 up = pole - axis * dot(pole, axis);
    up = dot(up, up) > 1e-8 ? normalize(up) : float3(0.0, 0.0, 1.0);
    float2 at = float2(dot(n, cross(axis, up)), dot(n, up));
    if ((p.info.y & kSkyMoonFace) != 0u) {
        // the face fills its texture; white is the disc's brightest point, as the built-in maria's 1.25
        float2 uv = float2(0.5 + 0.5 * at.x, 0.5 - 0.5 * at.y);
        float level = span > 0.0 ? max(log2(float(p.info.w) * span), 0.0) : 0.0;
        float3 face = sample_bindless_level(p.textures1.x, p.samplers1.x, uv, level).rgb;
        return (lit + p.physical[6].w) * (1.25 * face);
    }
    float maria = sky_noise(at * 2.3 + 5.0, 0x3c6ef372u) * 0.65 + sky_noise(at * 6.1 + 11.0, 0xa54ff53au) * 0.35;
    float shape = (lit + p.physical[6].w) * (1.0 + 0.5 * (0.5 - smoothstep(0.38, 0.62, maria)));
    return float3(shape, shape, shape);
}
// `pixel` the view ray's angle between two pixels, 0 when it has none: the face's mip
// source: own, manual 38 "The moon apart from its light"
float3 moon_disc(SkyParams p, float3 dir, float3 axis, float angular_radius, float3 irradiance, float pixel) {
    float v_r = versine(angular_radius);
    float v = versine_between(dir, axis);
    float soft = 1.0 - smoothstep(versine(angular_radius * 0.94), versine(angular_radius * 1.08), v);
    if (soft <= 0.0) return float3(0.0, 0.0, 0.0);
    float x2 = saturate(v / max(v_r, 1e-12));
    float omega = 2.0 * kPi * max(v_r, 1e-12);
    return min(irradiance * (kPi / omega) * moon_shape(p, dir, axis, x2, pixel / max(2.0 * angular_radius, 1e-6)) * soft, float3(kPhysicalMaxRadiance, kPhysicalMaxRadiance, kPhysicalMaxRadiance));
}

// the stars (manual 38): the catalogue's count to magnitude 6.5 in cells of six cube faces of 180 x 180, each its
// illuminance through the air (physical[3].z magnitude 0's, physical[9].rgb the zenith's optical depth) over a gaussian of 0.6 pixels
static const float kStarMag[9] = { -1.0, 0.0, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 6.5 };
static const float kStarLogCount[9] = { 0.0, 0.47712, 1.11394, 1.69020, 2.24551, 2.72016, 3.21722, 3.70978, 3.95952 };
// source: forde2026, thurmond2003, own, manual 38 "The night sky"
float star_magnitude(float u) {
    float lc = log10(max(u * pow(10.0, kStarLogCount[8]), 1.0));
    float m = kStarMag[0] - 0.46;
    [unroll] for (int k = 0; k < 8; ++k)
        if (lc >= kStarLogCount[k]) m = lerp(kStarMag[k], kStarMag[k + 1], saturate((lc - kStarLogCount[k]) / (kStarLogCount[k + 1] - kStarLogCount[k])));
    return m;
}
// the relative airmass towards a zenith cosine (Schaefer 1993)
// source: schaefer1993
float sky_airmass(float c) { c = max(c, 0.0); return 1.0 / (c + 0.025 * exp(-11.0 * c)); }
// a view direction in the stars' frame: turned back by the hour angle about the axis the sun's arc turns about
// source: marschner2022, own, manual 38 "The night sky"
float3 star_frame(SkyParams p, float3 dir) {
    float angle = -p.shape.w * kPi / 180.0;
    float3 axis = normalize(p.shape.xyz);
    float s = sin(angle), c = cos(angle);
    return dir * c + cross(axis, dir) * s + axis * dot(axis, dir) * (1.0 - c);
}
// one cell's star seen along d over a gaussian of sigma, 0 when the cell holds none
// source: teschner2003, jensen2001, osborn2015, own, manual 38 "The night sky"
float3 star_cell(SkyParams p, float3 d, int2 cell, uint face, float sigma, float airmass) {
    if (any(cell < int2(0, 0)) || any(cell > int2(179, 179))) return float3(0.0, 0.0, 0.0);
    uint h = hash_u32(uint(cell.x) * 73856093u ^ uint(cell.y) * 19349663u ^ (face + 1u) * 83492791u);
    float2 centre = (float2(cell) + 0.5) / 90.0 - 1.0;
    float q = 1.0 + dot(centre, centre);
    float omega = (1.0 / 8100.0) / (q * sqrt(q));
    if (hash_unit(h) >= pow(10.0, kStarLogCount[8]) * omega / (4.0 * kPi)) return float3(0.0, 0.0, 0.0);
    float side = (face & 1u) == 0u ? 1.0 : -1.0;
    float2 at = (float2(cell) + 0.35 + 0.3 * float2(hash_unit(h ^ 0x68bc21ebu), hash_unit(h ^ 0x02e5be93u))) / 90.0 - 1.0;
    float3 star = face < 2u ? float3(side, at.x, at.y) : face < 4u ? float3(at.x, side, at.y) : float3(at.x, at.y, side);
    float3 off = normalize(star) - d;
    float g = exp(-dot(off, off) / (2.0 * sigma * sigma)) / (2.0 * kPi * sigma * sigma);
    float magnitude = star_magnitude(hash_unit(h ^ 0x967a889bu));
    // scintillation: a deviation of 0.1 at the zenith growing as the airmass to the 1.5 (Young 1967), new each 60th of a second
    float twinkle = max(0.0, 1.0 + min(0.1 * pow(airmass, 1.5), 1.0) * (hash_unit(h ^ hash_u32(uint(p.physical[8].w) + 0x1b873593u)) - 0.5) * 3.4641);
    float3 tint = lerp(float3(0.78, 0.86, 1.0), float3(1.0, 0.86, 0.7), hash_unit(h ^ 0x5bd1e995u));
    return tint / luminance_of(tint) * (pow(10.0, -0.4 * magnitude) * twinkle * g);
}
// across a face's edge: the edge cell of the face of d's second-largest axis, whose star may reach over the seam
// source: own, manual 38 "The night sky"
float3 seam_star(SkyParams p, float3 d, uint face, float sigma, float airmass) {
    float3 a = abs(d);
    uint axis = face / 2u;
    float ax = axis == 0u ? -1.0 : a.x, ay = axis == 1u ? -1.0 : a.y, az = axis == 2u ? -1.0 : a.z;
    uint k = (ax >= ay && ax >= az) ? 0u : (ay >= az ? 1u : 2u);
    float s = k == 0u ? d.x : (k == 1u ? d.y : d.z);
    float2 uv = (k == 0u ? d.yz : (k == 1u ? d.xz : d.xy)) / abs(s);
    int2 cell = clamp(int2(floor(uv * 90.0 + float2(90.0, 90.0))), int2(0, 0), int2(179, 179));
    return star_cell(p, d, cell, k * 2u + (s > 0.0 ? 0u : 1u), sigma, airmass);
}
// source: own, manual 38 "The night sky"
float3 sky_stars(SkyParams p, float3 d, float3 through, float airmass, float pixel, float3 behind) {
    float sigma = 0.6 * pixel;
    // no star where the brightest would be a thousandth of the sky behind it
    float peak = p.physical[3].z * 3.83 * through.g / (2.0 * sigma * sigma);
    if (!(peak * 1000.0 > luminance_of(behind))) return float3(0.0, 0.0, 0.0);
    float3 a = abs(d);
    float2 uv;
    uint face;
    if (a.x >= a.y && a.x >= a.z) { uv = d.yz / a.x; face = d.x > 0.0 ? 0u : 1u; }
    else if (a.y >= a.z) { uv = d.xz / a.y; face = d.y > 0.0 ? 2u : 3u; }
    else { uv = d.xy / a.z; face = d.z > 0.0 ? 4u : 5u; }
    // the pixel's cell, and the cells across its nearer edges only where a star there (0.35 of a cell in) reaches within 4 sigma
    float2 g = uv * 90.0 + float2(90.0, 90.0);
    int2 own = clamp(int2(floor(g)), int2(0, 0), int2(179, 179));
    float3 sum = star_cell(p, d, own, face, sigma, airmass);
    float2 f = g - float2(own);
    float2 cell_angle = sqrt(float2(1.0 + uv.y * uv.y, 1.0 + uv.x * uv.x)) / ((1.0 + dot(uv, uv)) * 90.0);
    bool2 near = (min(f, 1.0 - f) + 0.35) * cell_angle < 4.0 * sigma;
    if (near.x || near.y) {
        int2 toward = int2(f.x < 0.5 ? -1 : 1, f.y < 0.5 ? -1 : 1);
        if (near.x) sum += star_cell(p, d, own + int2(toward.x, 0), face, sigma, airmass);
        if (near.y) sum += star_cell(p, d, own + int2(0, toward.y), face, sigma, airmass);
        if (near.x && near.y) sum += star_cell(p, d, own + toward, face, sigma, airmass);
        int2 beyond = own + toward;
        if ((near.x && (beyond.x < 0 || beyond.x > 179)) || (near.y && (beyond.y < 0 || beyond.y > 179))) sum += seam_star(p, d, face, sigma, airmass);
    }
    return sum * through * (p.physical[3].z * kPi);
}

// the Milky Way (manual 38): the source's sky in the stars' frame (textures0.y) times its centre's luminance
// a unit direction's octahedral coordinates in [-1, 1], +y the upper half (render.cpp's milky_way_texels decodes them)
float2 sky_octahedral(float3 d) {
    // source: cigolle2014
    float3 n = d / (abs(d.x) + abs(d.y) + abs(d.z));
    float2 o = n.xz;
    if (n.y < 0.0) o = (1.0 - abs(n.zx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.z >= 0.0 ? 1.0 : -1.0);
    return o;
}
// source: own, manual 38 "The night sky"
float3 milky_way(SkyParams p, float3 d, float3 through) {
    float e = sample_bindless_level(p.textures0.y, p.samplers0.y, sky_octahedral(d) * 0.5 + 0.5, 0.0).r;
    float band = e * e * 1.5;
    return float3(0.96, 0.98, 1.0) * through * (p.physical[9].w * band);
}

// what the environment bake and skies without a camera read: no weather zones
public struct NoWeatherZones : IWeatherZones {
    // source: own, manual 38 "The zones on the GPU"
    public uint zone_count() { return 0u; }
    // source: own, manual 38 "The zones on the GPU"
    public WeatherZoneRecord zone(uint i) { WeatherZoneRecord z = (WeatherZoneRecord)0; return z; }
};

// a cloud plane's sky at a point: its cover, what the land makes of it (cloud_ground.slang), the height its heaps would stand on
struct LayerSky { float coverage; CloudLand land; float base; uint layer; };
// source: own, manual 38 "The layer tier"
LayerSky layer_sky(SkyParams p, uint layer, float3 cover, float3 land) {
    LayerSky sky;
    sky.layer = layer;
    sky.coverage = layer == 0u ? cover.x : p.cloud_land.second.x;
    sky.land = land_plane(p.cloud_land, layer, land, cover.z);
    sky.base = layer == 0u ? land.x : p.cloud_land.own.w;
    return sky;
}
// a place of the weather map and, `over_land`, both squares of the land's map there
struct MapReads { float4 cell, ground, standing; };
// the indices are the parameters' own: GLES takes no index a pixel chose; source: own, manual 38 "The layer tier"
MapReads map_reads(uint map, uint map_sampler, float2 uv, uint land, uint land_sampler, float2 at, bool over_land) {
    MapReads r;
#if JAGE_SLOT_SEPARATE
    // WGSL reads the three in a loop: one slot ladder for all (manual 07, "Pass textures")
    float4 texels[3];
    for (uint k = 0u; k < 3u; ++k) {
        texels[k] = float4(0.0, 0.0, 0.0, 0.0);
        if (k == 0u || over_land) texels[k] = sample_bindless_level(k == 0u ? map : land, k == 0u ? map_sampler : land_sampler, k == 0u ? uv : at + float2(k == 2u ? 0.5 : 0.0, 0.0), 0.0);
    }
    r.cell = texels[0];
    r.ground = texels[1];
    r.standing = texels[2];
#else
    r.cell = sample_bindless_level(map, map_sampler, uv, 0.0);
    r.ground = r.standing = float4(0.0, 0.0, 0.0, 0.0);
    if (over_land) {
        r.ground = sample_bindless_level(land, land_sampler, at, 0.0);
        r.standing = sample_bindless_level(land, land_sampler, at + float2(0.5, 0.0), 0.0);
    }
#endif
    return r;
}

// the layer's cover from the weather map the volumetric clouds read (manual 38): the map's cells scaled so the
// sky's share is the coverage, closing into a deck from 0.9; past the map's window, or without one, the coverage itself; source: own, manual 38 "The layer tier"
float layer_cover(SkyParams p, float2 plan, LayerSky sky, float2 world) {
    float cover = sky.coverage, coverage = sky.coverage;
    if (p.cloud_map.w > 0.5 && p.textures0.z != 0u) {
        float2 uv = (plan - p.cloud_map.xy) / kCloudWindow;
        if (sky.layer != 0u) uv += kSecondAside / kCloudWindow;
        if (all(uv >= 0.0) && all(uv <= 1.0)) {
            bool over_land = sky.land.strength > 0.0 && has_land(p.cloud_land) && p.textures1.y != 0u;
            MapReads m = map_reads(p.textures0.z, p.samplers0.z, uv, p.textures1.y, p.samplers1.y, land_uv(p.cloud_land, world), over_land);
            float cell = over_land ? land_cell(p.cloud_land, sky.land, m.cell.r, m.ground, m.standing, world, coverage, sky.base) : m.cell.r;
            cover = layer_cell_cover(cell, coverage);
        }
    }
    return layer_closed_cover(cover, coverage);
}
// the layer's mask at a point: the map's cover, the hash noise's structure inside a cell
// source: own, manual 38 "The layer tier"
float layer_mask(SkyParams p, float2 world, float2 drift, LayerSky sky, uint seed, uint octaves, float lod) {
    if (p.cloud_map.w > 1.5) return cloud_mask(cloud_fbm2(cloud_map_coords(world + p.render_origin.xz, drift), seed, octaves, lod), sky.coverage);
    float cover = layer_cover(p, world + p.render_origin.xz + drift, sky, world + p.render_origin.xz);
    if (cover <= 0.0) return 0.0;
    // faded in over a cell's lowest cover: the mask's threshold at a cover near 0 would cut a hard edge where the noise stands above it
    return cloud_mask(cloud_fbm2(cloud_map_coords(world + p.render_origin.xz, drift), seed, octaves, lod), cover) * smoothstep(0.0, 0.12, cover);
}

// towards the body that lights the cloud layer: the sun, or the moon once it is brighter
// source: own, manual 38 "The layer tier"
float3 layer_body(SkyParams p) { return normalize(p.sun_irradiance.w < 0.0 ? p.physical[4].xyz : p.sun_direction.xyz); }

// the layer's light `far` m away, `slant` times its rise, through the air before it, and what of the sky `behind` that air sends
// source: own, manual 38 "The layer tier"
float3 layer_air(SkyParams p, float far, float slant, float3 cloud, float3 behind) {
    float through = exp(-abs(p.sun_irradiance.w) * far);
    return cloud * through + behind * ((1.0 - through) / max(1.0 - through + through * slant * p.ground.w, 1e-6));
}

static const float kLayerDeckGlow = 3.7;  // a closed layer's own light over a single cloud's

// one plane of clouds where a rising ray meets it: its light, and how much of what lies behind it hides
// source: own, manual 38 "The layer tier"
float4 cloud_plane<Z : IWeatherZones>(SkyParams p, float3 cam, float3 dir, float base, uint layer, float3 ambient, float3 haze, float3 behind, float horizon_fade, Z zones) {
    float t = (base - cam.y) / dir.y;
    float2 world = cam.xz + dir.xz * t, drift = p.physical[2].zw;
    float3 cover = float3(p.physical[2].xy, p.cloud_land.own.x), land = float3(p.cloud_land.own.y, p.cloud_land.sky.xy);
    if (zones.zone_count() > 0u) cover = zone_cloud_land(zones, cover, world, land);
    LayerSky sky = layer_sky(p, layer, cover, land);
    float coverage = sky.coverage, density = layer == 0u ? cover.y : p.cloud_land.second.y;
    float3 sun = layer_body(p), sun_irr = p.sun_irradiance.rgb;
    uint seed = p.info.z + layer;
    float lod = clamp(7.0 - log2(max(t * 0.0016, 1.0) / 40.0), 3.0, 6.0);
    float mask = coverage > 0.0 ? layer_mask(p, world, drift, sky, seed, 5u, lod) : 0.0;
    float tau = mask * density * 14.0;
    if (tau <= 0.001) return float4(0.0, 0.0, 0.0, 0.0);
    // the light through the layer towards the sun: the mask a little way up the sun's ray
    float thick = max(p.physical[3].x, 50.0);
    float2 toward = sun.xz * (thick * 0.6 / max(sun.y, 0.2));
    float lit_mask = layer_mask(p, world + toward, drift, sky, seed, 4u, lod);
    float tau_sun = lit_mask * density * 14.0 * 0.6;
    float beer = exp(-tau_sun);
    float powder = 1.0 - exp(-2.0 * tau);
    float3 direct = sun_irr * (beer * lerp(1.0, powder * 2.0, 0.5) * (0.28 + 0.12 * cloud_phase(dot(dir, sun))));
    float3 under = ambient * (0.7 + 0.3 * exp(-tau * 0.3)) * lerp(1.0, 0.8, saturate(tau / 6.0));
    // a thick layer scatters the sun's light inside itself and glows with it however little reaches the far side; closed as brightly as the marched deck
    float glow = p.cloud_map.w > 1.5 ? 1.0 : lerp(1.0, kLayerDeckGlow, smoothstep(0.6, 0.85, coverage));
    float3 multiple = sun_irr * (max(sun.y, 0.0) * 0.12 * glow * (1.0 - exp(-tau * 0.6)));
    float3 cloud = direct + under + multiple;
    return float4(lerp(p.cloud_map.w > 1.5 ? cloud : layer_air(p, t, 1.0 / dir.y, cloud, behind), haze, 1.0 - horizon_fade), 1.0 - exp(-tau));
}

// the base cloud layer, the second one and the cirrus above them as (radiance, transmittance) along `dir`; the cover over the weather zones'
// footprints; `share` of the layers draws, and `cirrus_share` of the 2D cirrus: 0 where the volumetric clouds march its volume
float4 sky_cloud_layer<Z : IWeatherZones>(SkyParams p, float3 dir, float3 ambient, float3 haze, float3 behind, bool base_layer, float share, float cirrus_share, Z zones) {
    // source: own, manual 38 "The layer tier"
    float3 cam = float3(p.physical[1].x, p.physical[1].y + p.render_origin.y, p.physical[1].z);  // the height the world's
    float base = p.physical[1].w;
    float coverage = p.physical[2].x;
    float2 drift = p.physical[2].zw;
    float3 sun = layer_body(p);
    float3 sun_irr = p.sun_irradiance.rgb;
    float cos_sun = dot(dir, sun);
    float3 radiance = float3(0.0, 0.0, 0.0);
    float trans = 1.0;
    if (dir.y <= 0.004) return float4(radiance, trans);
    float horizon_fade = smoothstep(0.004, 0.12, dir.y);
    uint seed = p.info.z;
    bool second = p.cloud_land.second.x > 0.0;
    // the lower plane first
    uint swapped = second && p.cloud_land.second.w < base ? 1u : 0u;
    for (uint k = 0u; k < 2u && base_layer; ++k) {
        uint layer = k ^ swapped;
        float at = layer == 0u ? base : p.cloud_land.second.w;
        if (cam.y >= at || (layer == 0u ? coverage <= 0.0 && zones.zone_count() == 0u : !second)) continue;
        float4 plane = cloud_plane(p, cam, dir, at, layer, ambient, haze, behind, horizon_fade, zones);
        float a = plane.a * horizon_fade * share;
        radiance += plane.rgb * a * trans;
        trans *= 1.0 - a;
    }
    float cirrus = p.physical[3].y;
    if (cirrus_share > 0.0 && cirrus > 0.001 && cam.y < 9000.0) {
        float t = (9000.0 - cam.y) / dir.y;
        float2 world = cam.xz + dir.xz * t;
        float2 q = cloud_map_coords(world + p.render_origin.xz, drift * 1.6) * float2(0.45, 1.7);
        float n = cloud_fbm2(q, seed + 913u, 4u, 4.0);
        float coverage_c = cloud_mask(n, cirrus * 0.7);
        float streak = coverage_c * cirrus * smoothstep(0.02, 0.25, dir.y) * cirrus_share;
        float3 cloud = sun_irr * (0.2 + 0.08 * cloud_phase(cos_sun)) + ambient * 0.55;
        float a = streak * 0.32;
        radiance += cloud * a * trans;
        trans *= 1.0 - a;
    }
    return float4(radiance, trans);
}

// The cloud layer per pixel (manual 38): sky_clouds.slang's heaps from the material's weather map and relief
struct SkyLayerTexels : ILayerTexels {
    uint map_index, map_sampler, relief_index, relief_sampler, ground_index, ground_sampler;  // the parameters' own: GLES takes no index a pixel chose
    CloudLandBlock block;
    LayerSky sky;
    float2 world;  // from the window's plan to the world
    // source: own, manual 38 "The layer tier"
    float4 map(float2 uv, float2 plan) {
        bool over_land = sky.land.strength > 0.0 && has_land(block) && ground_index != 0u;
        float2 xz = plan + world;
        MapReads m = map_reads(map_index, map_sampler, uv, ground_index, ground_sampler, land_uv(block, xz), over_land);
        return over_land ? land_heap(block, sky.land, m.cell, m.ground, m.standing, xz, sky.coverage, sky.base) : m.cell;
    }
    float4 relief(float2 tile, float level) { return sample_bindless_level(relief_index, relief_sampler, tile, level); }  // source: own, manual 38 "The layer tier"
};
// what the layer takes from the frame: the camera's place in the weather map's window and m under the base, cover and density, the sky's light
public struct LayerView {
    public float2 plan;
    public float rise, coverage, density;
    public float3 ambient;
};
// before the sky's map its slots are the parameters' own; the full sky's hold the camera, the drift and the cover elsewhere
// source: own, manual 38 "The layer tier"
public LayerView layer_view_mapped(SkyParams p) {
    LayerView v;
    v.plan = p.physical[8].xy;
    v.rise = p.physical[8].z;
    v.coverage = p.physical[3].x;
    v.density = p.physical[3].y;
    v.ambient = p.physical[0].rgb;
    return v;
}
// source: own, manual 38 "The layer tier"
LayerView layer_view(SkyParams p, float3 ambient) {
    LayerView v;
    v.plan = p.physical[1].xz + p.render_origin.xz + p.physical[2].zw - p.cloud_map.xy;
    v.rise = p.physical[1].w - p.physical[1].y - p.render_origin.y;
    v.coverage = p.physical[2].x;
    v.density = p.physical[2].y;
    v.ambient = ambient;
    return v;
}
// (radiance, transmittance) of one plane of heaps towards `dir`, its terms sky_layer_pixel's
// source: own, manual 38 "The layer tier"
float4 sky_layer_plane<Z : IWeatherZones>(SkyParams p, LayerView view, uint layer, float3 dir, float pixel, float3 behind, float2 camera, Z zones) {
    float4 none = float4(0.0, 0.0, 0.0, 1.0);
    float rise = view.rise;
    if (layer != 0u) {
        rise += p.cloud_land.second.w - p.cloud_land.own.z;
        if (rise <= 0.0) return none;
    }
    LayerRay ray = layer_ray(dir, rise);
    float2 ahead = ray.ahead;
    float3 cover = float3(view.coverage, view.density, p.cloud_land.own.x), land = float3(p.cloud_land.own.y, p.cloud_land.sky.xy);
    if (zones.zone_count() > 0u) cover = zone_cloud_land(zones, cover, camera + ahead * ray.run, land);
    LayerSky sky = layer_sky(p, layer, cover, land);
    float coverage = sky.coverage, density = layer == 0u ? cover.y : p.cloud_land.second.y;
    if (coverage <= 0.0 || density <= 0.0) return none;
    float2 plan = view.plan;
    if (layer != 0u) plan += kSecondAside;
    SkyLayerTexels texels;
    texels.map_index = p.textures0.z;
    texels.map_sampler = p.samplers0.z;
    texels.relief_index = p.textures0.w;
    texels.relief_sampler = p.samplers0.w;
    texels.ground_index = p.textures1.y;
    texels.ground_sampler = p.samplers1.y;
    texels.block = p.cloud_land;
    texels.sky = sky;
    texels.world = camera + p.render_origin.xz - plan;
    LayerOutline o = layer_outline(texels, ray, plan + ahead * ray.run, p.cloud_map.xy, coverage, pixel);
    LayerHeap under = o.under;
    float4 relief = o.relief;
    float closed = o.closed, side = o.side, top = o.top;
    float hidden = lerp(o.hides * saturate(0.6 + density), 1.0, closed) * smoothstep(0.004, 0.05, dir.y) * (1.0 - p.cloud_map.z);
    if (hidden <= 0.0) return none;
    // the light: through the heap's height above an underside, by the way it faces on a side, bright on a thin rim before the sun
    float3 sun = layer_body(p);
    float low = length(sun.xz);
    float2 along = sun.xz / max(low, 1e-3);
    float s = saturate(1.0 + under.away / under.size);
    float thick = under.tall * sqrt(1.0 - s * s) * (0.65 + 0.7 * relief.r);
    float beneath = lerp(1.0, exp(-thick / 260.0 * density * 2.5), 0.7);
    float facing = -dot(ahead, along) * sqrt(1.0 - top * top) * low + top * sun.y;
    float wall = (0.5 + 0.42 * max(facing, -0.35) + 0.42 * top + 0.3 * (relief.r - 0.5)) * (1.0 + 1.1 * saturate(facing));
    float thin = exp(-max(o.cut, 0.0) / 70.0) * (1.0 - closed);
    float bumps = -dot(relief.gb - 0.5, along) * lerp(0.35 - 0.21 * closed, 1.2, side) + (relief.a - 0.5) * 0.35 * max(0.8 * side, 0.6 * o.rim);
    // under a low body the lumps' dark sides are held back: they would stand as dots on a lit cloud
    float level = smoothstep(0.75, 1.0, low), grains = lerp(0.5, 0.15, level);
    float lit = (lerp(beneath, wall, side) + 0.3 * thin * (1.0 - side)) * (1.0 + clamp(bumps, lerp(-0.45, -0.15, level), 0.45));
    lit = lerp(lit, exp(-8.4 * density), closed);
    float phase = 0.28 + 0.12 * cloud_phase(dot(dir, sun)) * (0.3 + 0.7 * thin);
    // an underside darkens with the cloud over it and lightens towards the light: one more look at the map, a step that way
    float pace = min(0.5 * under.size, 450.0);
    float lean = clamp((layer_heap(texels, plan + ahead * ray.run + along * pace, o.reach).away - under.away) / pace, -1.0, 1.0) * low;
    float shade = (0.62 + 0.75 * exp(-thick * (1.25 - 0.5 * o.fine) / 700.0)) * (1.0 + 0.45 * lean) * (1.0 + grains * (o.fine - 0.5) + 0.35 * (0.5 - relief.r));
    shade = lerp(1.0, shade, (1.0 - side) * (1.0 - closed));
    lit *= shade * (1.0 + grains * (o.fine - 0.5) * side);
    // a thick deck's own light (sky_cloud_layer), darker under its lumps
    float glow = lerp(1.0, kLayerDeckGlow, smoothstep(0.6, 0.85, coverage));
    float deck = 1.0 - closed * (0.45 * (relief.r - 0.5) - 0.5 * ((kFieldFar - o.reach - under.away) / kFieldSpan - 0.35));
    float inside = max(sun.y, 0.0) * 0.12 * glow * (1.0 - exp(-8.4 * density)) * (1.0 - 0.5 * side) * deck * lerp(0.65, 1.0, closed) * shade;
    // what the heap sends on forwards from inside: it glows around the sun, a big one less than a small one
    float through = 0.09 * hg_phase(dot(dir, sun), 0.62) * lerp(0.55, 1.0, exp(-lerp(thick, 0.7 * under.size, side) / 600.0)) * (1.0 - closed);
    float3 cloud = p.sun_irradiance.rgb * (lit * phase * 0.9 + inside + through) + view.ambient * (0.58 + 0.22 * max(side, closed)) * (0.5 + 0.5 * shade);
    cloud = layer_air(p, o.far, o.far / ray.rise, cloud, behind);
    return float4(cloud * hidden, 1.0 - hidden);
}
// (radiance, transmittance) of the layer and the second one towards `dir`, `behind` the sky they stand before, `pixel` the ray's angle over a pixel,
// `camera` the camera's plan; source: own, manual 38 "The layer tier"
public float4 sky_layer_pixel<Z : IWeatherZones>(SkyParams p, LayerView view, float3 dir, float pixel, float3 behind, float2 camera, Z zones) {
    if (dir.y <= 0.004) return float4(0.0, 0.0, 0.0, 1.0);
#if JAGE_SLOT_SEPARATE
    // WGSL draws both planes in a loop, the nearer one first: one slot ladder for the two
    uint planes = p.cloud_land.second.x > 0.0 ? 2u : 1u;
    bool under = planes == 2u && p.cloud_land.second.w < p.cloud_land.own.z;
    float4 sum = float4(0.0, 0.0, 0.0, 1.0);
    for (uint k = 0u; k < planes; ++k) {
        float4 plane = sky_layer_plane(p, view, under ? 1u - k : k, dir, pixel, behind, camera, zones);
        sum = float4(sum.rgb + sum.w * plane.rgb, sum.w * plane.w);
    }
    return sum;
#else
    float4 near = sky_layer_plane(p, view, 0u, dir, pixel, behind, camera, zones);
    if (p.cloud_land.second.x <= 0.0) return near;
    float4 far = sky_layer_plane(p, view, 1u, dir, pixel, behind, camera, zones);
    if (p.cloud_land.second.w < p.cloud_land.own.z) {
        float4 lower = far;
        far = near;
        near = lower;
    }
    return float4(near.rgb + near.w * far.rgb, near.w * far.w);
#endif
}

struct LayerRainSky<Z : IWeatherZones> : IRainSky {
    SkyParams p;
    Z zones;
    RainField field;
    float4 texel(float2 uv) { return sample_bindless_level(p.textures0.z, p.samplers0.z, uv, 0.0); }  // source: own, manual 38 "The showers of a broken sky"
    // source: own, manual 38 "The showers of a broken sky"
    float2 over(float2 xz) {
        float2 world = xz + p.render_origin.xz;
        float set = p.cloud_land.air.z;
        float3 cover = float3(p.rain[0].w, 0.0, 0.0), land = float3(set, p.cloud_land.sky.xy);
        if (zones.zone_count() > 0u) cover = zone_cloud_land(zones, cover, xz, land);
        float4 ground = has_land(p.cloud_land) && p.textures1.y != 0u ? sample_bindless_level(p.textures1.y, p.samplers1.y, land_uv(p.cloud_land, world), 0.0) : float4(0.0, 0.0, 0.0, 0.0);
        return rain_over(field, p.cloud_land, cover.x, land.x == set ? 1.0 : land.x / max(set, 1.0), land.y, land.z, ground, world, p.render_origin.y);
    }
    float kept(float3 at) { return zone_outside(zones, at + float3(0.0, p.render_origin.y, 0.0)); }  // source: own, manual 38 "The showers of a broken sky"
};
// The layer's pixel behind the rain of its clouds (manual 38, "Rain from the clouds")
// source: own, manual 38 "The showers of a broken sky"
public float4 sky_layer_rained<Z : IWeatherZones>(SkyParams p, LayerView view, float3 dir, float pixel, float3 behind, float3 cam, Z zones) {
    float4 layer = sky_layer_pixel(p, view, dir, pixel, behind, cam.xz, zones);
    RainField f;
    f.place = p.rain[0]; f.fall = p.rain[1]; f.fold = p.rain[2];
    float up = p.rain[3].z - cam.y;
    if (!rain_showers(f) || up <= 0.0 || dir.y <= -0.02) return layer;
    LayerRainSky<Z> sky;
    sky.p = p;
    sky.zones = zones;
    sky.field = f;
    RainLight light;
    light.towards = layer_body(p);
    light.direct = p.sun_irradiance.rgb;
    light.sky = view.ambient + p.ground.rgb * p.sun_irradiance.rgb * (0.5 * max(light.towards.y, 0.0));   // and what the ground sends back
    float height = cam.y + p.render_origin.y, far = min(up / max(dir.y, 1e-4), kVeilReach);
    if (height > 0.0 && dir.y < 0.0) far = min(far, height / -dir.y);   // the planet's ground
    RainVeil veil = rain_veil(sky, f, light, p.rain[3].xyw, cam, dir, 0.0, far, 0.0, kVeilCoarse, 0.5);
    float covers = 1.0 - veil.transmittance;
    if (covers <= 0.0) return layer;
    // the air over the clouds fills up towards the horizon, so what stands before the veil is a larger part of the sky's light there
    float over = max(p.ground.w, 1e-6), slant = (1.0 - exp(-over / max(dir.y, 0.004))) / over;
    float3 colour = layer_air(p, veil.weighted / covers, slant, veil.light / covers, behind);
    covers *= 1.0 - p.cloud_map.z;
    return float4(colour * covers + (1.0 - covers) * layer.rgb, (1.0 - covers) * layer.w);
}

// the volumetric clouds above the horizon as the weather drew them for the bake (clouds.slang's fsSkyDeck): (radiance, transmittance)
static const float kSkyDeckRows = 32.0;
bool sky_has_deck(SkyParams p) { return p.textures1.z != 0u; }  // source: own, manual 38 "Cloud shadows"
// source: own, manual 38 "Cloud shadows"
float4 sky_deck(SkyParams p, float3 dir) {
    float2 uv = float2(atan2(dir.z, dir.x) * (0.5 / kPi) + 0.5, clamp(sqrt(saturate(dir.y)), 0.5 / kSkyDeckRows, 1.0 - 0.5 / kSkyDeckRows));
    float4 c = sample_bindless_level(p.textures1.z, p.samplers1.z, uv, 0.0);
    return float4(c.rgb * p.physical[7].y, c.a);
}

// the physical sky up to its bodies: the table, the planet and the fog layer in col, the cloud layer as (radiance, transmittance)
public struct PhysicalParts {
    public float3 col;
    public float3 lut;
    public float4 clouds;
    public float reach;  // what of a body behind the cloud layer reaches the camera (the fog layer is the body's own term)
    public float3 ambient;  // the sky's light on the cloud layer
};
// source: own, manual 38 "The physical sky"
public PhysicalParts physical_parts<Z : IWeatherZones>(SkyParams p, float3 dir, bool baked, Z zones, float3 keep, float3 shafts = float3(1.0, 1.0, 1.0)) {
    float3 up = float3(0.0, 1.0, 0.0), level = normalize(float3(dir.x, 0.0, dir.z) + float3(0.0, 0.02, 0.0));
#if JAGE_SLOT_SEPARATE
    // WGSL reads the table's three places in a loop: one slot ladder for all (manual 07, "Pass textures")
    float3 places[3] = {up, dir, level}, table[3];
    for (uint k = 0u; k < 3u; ++k) table[k] = physical_table(p, places[k]);
    float3 zenith = table[0], ahead = table[1], haze = table[2];
#else
    float3 zenith = physical_table(p, up), ahead = physical_table(p, dir), haze = physical_table(p, level);
#endif
    // a weather zone of less fog keeps `keep` of the table's haze over the zenith, the light shafts `shafts` of all of it as of the clouds' air
    float3 lut = (zenith + (ahead - zenith) * keep) * shafts;
    // below the horizon the table holds the planet: its ground lit by the bodies and the sky over its curve, seen through the air
    float3 col = lut;
    float4 clouds = float4(0.0, 0.0, 0.0, 1.0);
    // clouds Off: neither the layer nor the cirrus, in the view or the bake (manual 38)
    bool off = (p.info.y & kSkyCloudsOff) != 0u;
    // the bake over the volumetric clouds reads their deck: its march took the air and the fog layer in front of them itself
    if (baked && sky_has_deck(p)) {
        PhysicalParts drawn;
        drawn.col = col;
        drawn.lut = lut;
        drawn.clouds = dir.y > 0.0 ? sky_deck(p, dir) : clouds;
        drawn.reach = drawn.clouds.w;
        drawn.ambient = float3(0.0, 0.0, 0.0);
        return drawn;
    }
    if (dir.y > 0.0 && !off) {
        float left = baked ? 1.0 : 1.0 - p.cloud_map.z;
        float cirrus_left = baked || (p.info.y & kSkyCirrusVolume) == 0u ? 1.0 : p.cloud_map.z > 0.0 ? left : 0.0;
        clouds = sky_cloud_layer(p, dir, (zenith * 0.9 + haze * 0.7) * 0.5, haze, col, baked || (p.info.y & (kSkyCloudLayer | kSkyLayerPixels)) == kSkyCloudLayer, left, cirrus_left, zones);
    }
    float reach = clouds.w;
    // the clouds above the fog layer through it (physical[7].x its vertical column above the camera): the table's fog in front of them
    if (p.physical[7].x > 0.0 && dir.y > 0.0) {
        float through = exp(-p.physical[7].x / max(dir.y, 0.004));
        clouds = float4(clouds.rgb * through, 1.0 - (1.0 - clouds.w) * through);
    }
    PhysicalParts parts;
    parts.col = col;
    parts.lut = lut;
    parts.clouds = clouds;
    parts.reach = reach;
    parts.ambient = (zenith * 0.9 + haze * 0.7) * 0.5;
    return parts;
}

// the stars and the Milky Way towards r.dir above the horizon, through the fog layer above the camera; `behind` the sky they are on
// source: own, manual 38 "The night sky"
float3 night_sky(SkyParams p, SkyRay r, float3 behind, float layer_column) {
    if ((p.info.y & kSkyNight) == 0u) return float3(0.0, 0.0, 0.0);
    float3 d = star_frame(p, r.dir);
    float airmass = sky_airmass(r.dir.y);
    float3 through = exp(-(p.physical[9].rgb * airmass + layer_column / max(r.dir.y, 0.004)));
    float pixel = max(length(r.dx), length(r.dy));
    float3 night = pixel > 0.0 ? sky_stars(p, d, through, airmass, pixel, behind) : float3(0.0, 0.0, 0.0);
    if ((p.info.y & kSkyMilkyWay) != 0u) night += milky_way(p, d, through);
    return night;
}

// what the moon's disc lets through of the stars behind it: nothing inside, all beside it (exactly 1 there)
// source: own, manual 38 "The moon apart from its light"
float beside_moon(float v, float inner, float outer) { return outer > inner ? smoothstep(inner, outer, v) : 1.0; }
// the sun, the moon and the night sky towards r.dir above the horizon; `behind` the sky they are on
// source: own, manual 38 "The physical sky"
public float3 physical_bodies(SkyParams p, SkyRay r, float3 behind) {
    float3 dir = r.dir;
    float3 sun = normalize(p.sun_direction.xyz);
    float4 layer = p.physical[6];
    float3 bodies = (p.info.y & kSkySunDisc) != 0u ? sky_disc(dir, sun, p.physical[3].w, p.physical[8].rgb * exp(-layer.x)) : float3(0.0, 0.0, 0.0);
    bodies += moon_disc(p, dir, normalize(p.physical[4].xyz), p.physical[4].w, p.physical[5].rgb * exp(-layer.y), max(length(r.dx), length(r.dy)));
    // a moon without light draws no disc and hides no star
    bool moon = max(p.physical[5].r, max(p.physical[5].g, p.physical[5].b)) > 0.0;
    float beside = moon ? beside_moon(versine_between(dir, normalize(p.physical[4].xyz)), versine(p.physical[4].w * 0.94), versine(p.physical[4].w * 1.08)) : 1.0;
    return bodies + night_sky(p, r, behind, p.physical[7].x) * beside;
}

// source: own, manual 38 "The physical sky"
float3 physical_sky<Z : IWeatherZones>(SkyParams p, SkyRay r, bool baked, Z zones, float3 keep, float3 shafts = float3(1.0, 1.0, 1.0)) {
    PhysicalParts parts = physical_parts(p, r.dir, baked, zones, keep, shafts);
    float3 col = parts.col * parts.clouds.w + parts.clouds.rgb;
    float4 layer = float4(0.0, 0.0, 0.0, 1.0);
    float reach = parts.reach;
    if (!baked && (p.info.y & kSkyLayerPixels) != 0u) {
        layer = sky_layer_rained(p, layer_view(p, parts.ambient), r.dir, max(length(r.dx), length(r.dy)), col, p.physical[1].xyz, zones);
        reach *= layer.w;
        float through = exp(-p.physical[7].x / max(r.dir.y, 0.004));  // the fog layer above the camera
        layer = float4(layer.rgb * through, 1.0 - (1.0 - layer.w) * through);
    }
    // the bodies and the stars lie behind the clouds
    float3 bodies = float3(0.0, 0.0, 0.0);
    if (!baked && r.dir.y > sin(p.physical[0].w) && reach > 1e-4) bodies = physical_bodies(p, r, parts.lut) * reach;
    return col * layer.w + layer.rgb + bodies;
}

// the low tier draws the physical sky from a map baked when its inputs change (manual 15)
// source: own, manual 15 "The low tier's sky map"
public bool sky_mapped(SkyParams p) { return (p.info.y & kSkyMap) != 0u; }
// the map: the longitude across u, the elevation over the table's horizon down v in square-root steps, which keep the horizon's
// detail as the sky-view table of Hillaire 2020 does
public float2 sky_map_uv(float3 dir, float horizon, float rows) {
    // source: hillaire2020, own, manual 15 "The low tier's sky map"
    float d = asin(clamp(dir.y, -1.0, 1.0)) - horizon;
    float v = d >= 0.0 ? 0.5 - 0.5 * sqrt(d / (0.5 * kPi - horizon)) : 0.5 + 0.5 * sqrt(-d / (0.5 * kPi + horizon));
    return float2(atan2(dir.x, -dir.z) / (2.0 * kPi) + 0.5, clamp(v, 0.5 / rows, 1.0 - 0.5 / rows));
}
// source: hillaire2020, own, manual 15 "The low tier's sky map"
public float3 sky_map_direction(float2 uv, float horizon) {
    float s = (0.5 - uv.y) * 2.0;
    float d = s >= 0.0 ? (0.5 * kPi - horizon) * s * s : -(0.5 * kPi + horizon) * s * s;
    float e = d + horizon, a = (uv.x - 0.5) * 2.0 * kPi;
    return float3(sin(a) * cos(e), sin(e), -cos(a) * cos(e));
}
// sky_disc from its terms of the frame (sky_map_terms): axis and outer versine, radiance scale and inner versine, 1 / versine(r)
// source: howarth2011, own, manual 15 "The low tier's sky map"
float3 mapped_disc(float3 dir, float4 axis, float4 scale, float inv) {
    float v = versine_between(dir, axis.xyz);
    if (v >= axis.w) return float3(0.0, 0.0, 0.0);
    float soft = 1.0 - smoothstep(scale.w, axis.w, v);
    float mu = sqrt(saturate(1.0 - saturate(v * inv)));
    return min(scale.rgb * ((1.0 - 0.6 * (1.0 - mu)) * soft), float3(kPhysicalMaxRadiance, kPhysicalMaxRadiance, kPhysicalMaxRadiance));
}
// the moon from its terms of the frame: the phase's shape in place of the limb darkening
// source: own, manual 15 "The low tier's sky map"
float3 mapped_moon(SkyParams p, float3 dir, float4 axis, float4 scale, float inv, float pixel) {
    float v = versine_between(dir, axis.xyz);
    if (v >= axis.w) return float3(0.0, 0.0, 0.0);
    float soft = 1.0 - smoothstep(scale.w, axis.w, v);
    return min(scale.rgb * (0.8 * moon_shape(p, dir, axis.xyz, saturate(v * inv), pixel * sqrt(0.125 * inv)) * soft), float3(kPhysicalMaxRadiance, kPhysicalMaxRadiance, kPhysicalMaxRadiance));
}
// the map towards dir: rgb the sky without its bodies, a what of a body reaches through
// source: own, manual 15 "The low tier's sky map"
public float4 sky_map_texel(SkyParams p, float3 dir) {
    float4 m = sample_bindless_level(p.textures1.w, p.samplers1.w, sky_map_uv(dir, p.physical[0].w, p.factors.w), 0.0);
    return float4(m.rgb * p.render_origin.w, m.a);  // the map's scale taken back
}
// the texel with the bodies behind it
// source: own, manual 15 "The low tier's sky map"
public float3 sky_from_map(SkyParams p, SkyRay r, float4 m) {
    float3 dir = r.dir;
    if (dir.y <= sin(p.physical[0].w)) return m.rgb;
    // the frame's terms decide first: no disc without its light, no stars at zero brightness
    float3 bodies = float3(0.0, 0.0, 0.0);
    if ((p.info.y & kSkySunDisc) != 0u && p.physical[7].z > 0.0) bodies += mapped_disc(dir, p.physical[1], p.physical[2], p.physical[7].x);
    if (p.physical[7].w > 0.0) bodies += mapped_moon(p, dir, p.physical[4], p.physical[5], p.physical[7].y, max(length(r.dx), length(r.dy)));
    if (p.physical[3].z > 0.0) bodies += night_sky(p, r, m.rgb, p.physical[6].x) * (p.physical[7].w > 0.0 ? beside_moon(versine_between(dir, p.physical[4].xyz), p.physical[5].w, p.physical[4].w) : 1.0);
    return m.rgb + bodies * m.a;
}

// a sky that is not the physical one: textures or one colour
// source: own, manual 15 "Sky textures"
float3 plain_sky(SkyParams p, SkyRay r) {
    if (p.info.x >= kSkyCube && p.info.x <= kSkyPanorama) return textured_sky(p, r);
    return p.tint.rgb;
}

// the sky's radiance towards `r.dir` (JAGE world); the physical sky's cloud layer covers the weather zones' footprints as they say
// and its haze keeps `keep` over the zenith (a zone of less fog)
public float3 sky_radiance_zoned<Z : IWeatherZones>(SkyParams p, SkyRay r, Z zones, float3 keep, float3 shafts = float3(1.0, 1.0, 1.0)) {
    // source: own, manual 38 "The zones on the GPU"
    if (p.info.x == kSkyPhysical) return physical_sky(p, r, false, zones, keep, shafts);
    return plain_sky(p, r);
}
// source: own, manual 38 "The physical sky"
public float3 sky_radiance(SkyParams p, SkyRay r) { NoWeatherZones none; return sky_radiance_zoned(p, r, none, float3(1.0, 1.0, 1.0)); }

// what the environment bake sees: without the sun, the moon and the stars (the lights carry them), with the cloud layer in every tier
// and the world's weather alone (no zones)
public float3 sky_radiance_baked(SkyParams p, SkyRay r) {
    // source: own, manual 38 "The physical sky"
    NoWeatherZones none;
    if (p.info.x == kSkyPhysical) return physical_sky(p, r, true, none, float3(1.0, 1.0, 1.0));
    return plain_sky(p, r);
}
