// The scene clipmap's march and the radiance of a hit (manual 15, "Scene clipmap"); included after scene_clipmap_common.slang.
import relief;
import snow_law;
#ifndef JAGE_CLIPMAP_BOXES
#define JAGE_CLIPMAP_BOXES 0
#endif
#ifndef JAGE_CLIPMAP_HIT
#define JAGE_CLIPMAP_HIT 0
#endif

Texture3D<uint> gSdf;

// the distance value of a window-relative voxel; 5 outside the window
// source: own, manual 15 "Scene clipmap"
uint sdf_at(uint level, int3 p) {
    const int n = n_voxels();
    if (any(p < 0) || any(p >= n)) return 5u;
    const ClipmapLevelGpu l = gFrame.level[level];
    const int tx = wrap_mod(p.x + l.wrap.x, n), ty = wrap_mod(p.y + l.wrap.y, n), tz = wrap_mod(p.z + l.wrap.z, n);
    return (gSdf.Load(int4(tx / 8, ty, l.origin.w + tz, 0)) >> uint(4 * (tx & 7))) & 15u;
}

// Floor division by two (source: own, manual 15 "Scene clipmap")
int3 floor_div2(int3 a) { return floor_div3(a, 2); }
// source: own, manual 15 "Scene clipmap"
int3 line_point(int3 o, int3 d, int i, int3 phase) { return o + ((d * i + phase) >> 10); }
// the texel of a window-relative cell in the cell textures
// source: own, manual 15 "Scene clipmap"
int3 march_cell_texel(uint level, int3 cell) {
    const int c = n_cells();
    const ClipmapLevelGpu l = gFrame.level[level];
    return int3(wrap_mod(cell.x + l.wrap.x / 2, c), wrap_mod(cell.y + l.wrap.y / 2, c), l.wrap.w + wrap_mod(cell.z + l.wrap.z / 2, c));
}

// A march's hit: metres (negative: escaped or reached `reach`), the level, the solid voxel and the free one before it, window-relative.
struct ClipmapHit {
    float metres;
    uint level;
    int3 solid;
    int3 free;
    bool has_free;
};

static const float kMarchEscaped = -1.0, kMarchUnresolved = -2.0;
// marches a ray from a free voxel to the first solid one: `reach` metres (all when negative), `limit` steps, `level_limit` of them before a coarser level goes on.
// `held` reads valid cells alone: past the outermost level's, inside its window, the ray ends unresolved, as without steps left; `cleared` metres were free.
ClipmapHit march_budget(uint level0, int3 start, int3 d, float reach, bool continuous, int limit, int level_limit, bool held, out float cleared) {
    // source: own, manual 15 "Scene clipmap"
    cleared = 0.0;
    int3 phase = int3(512, 512, 512);
    ClipmapHit h;
    h.metres = -1.0;
    h.level = level0;
    h.solid = start;
    h.free = start;
    h.has_free = false;
    uint level = level0;
    int3 base = start;
    int i = 1;
    int inside = 0;  // the last step inside the window
    int entered = 0;
    float travelled = 0.0;
    const int n = n_voxels();
    const float len = length(float3(d)) / 1024.0;
    const uint levels = gFrame.dims.z;
    for (int step = 0; step < limit; ++step) {
        const int3 p = line_point(base, d, i, phase);
        const bool unheld = held && (any(p < 2 * gFrame.valid_lo[level].xyz) || any(p >= 2 * gFrame.valid_hi[level].xyz));
        const bool slow = level + 1u < levels && step - entered >= level_limit;
        if (unheld || slow || any(p < gFrame.derived_lo[level].xyz) || any(p >= gFrame.derived_hi[level].xyz)) {
            // a skip past the edge steps back to the first voxel outside it
            if (!slow && i > inside + 1) { i = inside + 1; continue; }
            if (level + 1u >= levels) {
                if (unheld && all(p >= 0) && all(p < n)) h.metres = kMarchUnresolved;
                return h;
            }
            const int3 world = gFrame.level[level].origin.xyz + p;
            // Carry the fine voxel's parity and subvoxel position across a level boundary.
            if (continuous) phase = (((world & 1) << 10) + ((d * i + phase) & 1023)) >> 1;
            travelled += len * float(i) * gFrame.level[level].place.w;
            level += 1u;
            entered = step;
            base = floor_div2(world) - gFrame.level[level].origin.xyz;
            i = 0;
            inside = -1;
            continue;
        }
        const float at = travelled + len * float(i) * gFrame.level[level].place.w;
        if (reach >= 0.0 && at >= reach) return h;
        const uint k = sdf_at(level, p);
        if (k == 0u) {
            h.metres = at;
            h.level = level;
            h.solid = p;
            // the voxel one line step back; after a change of level it may be solid itself
            h.free = line_point(base, d, i - 1, phase);
            h.has_free = all(h.free >= 0) && all(h.free < n) && sdf_at(level, h.free) != 0u;
            return h;
        }
        cleared = at;
        h.free = p;
        h.level = level;
        inside = i;
        i += max(int(k) - 1, 1);
    }
    h.metres = kMarchUnresolved;
    return h;
}

// source: own, manual 15 "Scene clipmap"
ClipmapHit march_ray(uint level0, int3 start, int3 d, float reach, bool continuous) {
    float cleared;
    ClipmapHit h = march_budget(level0, start, d, reach, continuous, 320, 320, false, cleared);
    h.metres = h.metres < 0.0 ? kMarchEscaped : h.metres;
    return h;
}

// source: own, manual 15 "Scene clipmap"
ClipmapHit march(uint level0, int3 start, int3 d, float reach) {
    return march_ray(level0, start, d, reach, false);
}

#if JAGE_CLIPMAP_BOXES
static const uint kBoxStride = 6u;
StructuredBuffer<float4> gBoxes;  // centre and radius, three axes and extents, albedo, emission and reach

// the ray against a box (slabs in the box's frame); the entry distance or a negative number
// source: pharr2023, own, manual 15 "Scene clipmap"
float box_entry_normal(float3 o, float3 dir, uint b, out float3 normal) {
    normal = -dir;
    const float3 c = gBoxes[b * kBoxStride].xyz;
    float t0 = 0.0, t1 = 1e30;
    for (uint k = 0u; k < 3u; ++k) {
        const float4 axis = gBoxes[b * kBoxStride + 1u + k];
        const float oc = dot(o - c, axis.xyz), dd = dot(dir, axis.xyz);
        if (abs(dd) < 1e-8) { if (abs(oc) > axis.w) return -1.0; continue; }
        float a = (-axis.w - oc) / dd, e = (axis.w - oc) / dd;
        if (a > e) { const float s = a; a = e; e = s; }
        if (a >= t0) { t0 = a; normal = dd > 0.0 ? -axis.xyz : axis.xyz; }
        t1 = min(t1, e);
        if (t0 > t1) return -1.0;
    }
    return t0;
}
// source: own, manual 15 "Scene clipmap"
float box_entry(float3 o, float3 dir, uint b) {
    float3 normal;
    return box_entry_normal(o, dir, b, normal);
}
// Whether a ray from inside a moving box is out of it within half its shortest side: a cell in a box's corner stands in front of the round body in it.
// source: own, manual 15 "Scene clipmap"
bool leaves_box(float3 o, float3 dir, uint b) {
    float way = 1e30, least = 1e30;
    for (uint k = 0u; k < 3u; ++k) {
        const float4 axis = gBoxes[b * kBoxStride + 1u + k];
        const float along = dot(dir, axis.xyz), at = dot(o - gBoxes[b * kBoxStride].xyz, axis.xyz);
        least = min(least, axis.w);
        if (abs(along) >= 1e-8) way = min(way, (axis.w - (along > 0.0 ? at : -at)) / abs(along));
    }
    return way < least;
}
#endif

// source: ramamoorthi2001, own, manual 15 "Scene clipmap"
float3 sky_sh_value(float4 sh[7], float3 n) {
    const float4 nn = float4(n, 1.0);
    float3 r = float3(dot(sh[0], nn), dot(sh[1], nn), dot(sh[2], nn));
    const float4 vb = n.xyzz * n.yzzx;
    r += float3(dot(sh[3], vb), dot(sh[4], vb), dot(sh[5], vb));
    r += sh[6].rgb * (n.x * n.x - n.y * n.y);
    return max(r, float3(0.0, 0.0, 0.0));
}
// source: own, manual 15 "Scene clipmap"
float3 sky_irradiance(float3 n) { return sky_sh_value(gFrame.sky_sh, n); }
// the sky's radiance along a unit direction
// source: own, manual 15 "Scene clipmap"
float3 sky_radiance(float3 d) { return sky_sh_value(gFrame.sky_radiance_sh, d); }
// source: cigolle2014
float3 octahedral_normal(uint packed) {
    const float2 e = float2(float(int(packed << 16u) >> 16), float(int(packed) >> 16)) / 32767.0;
    float3 v = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0) v.xy = (1.0 - abs(v.yx)) * select(v.xy >= 0.0, float2(1.0, 1.0), float2(-1.0, -1.0));
    return normalize(v);
}
// a unit vector from two octahedral coordinates in 0..1
// source: cigolle2014
float3 octahedral_unit(float2 uv) {
    const float2 e = uv * 2.0 - 1.0;
    float3 v = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0) v.xy = (1.0 - abs(v.yx)) * select(v.xy >= 0.0, float2(1.0, 1.0), float2(-1.0, -1.0));
    return normalize(v);
}
// source: khronos-data-format
float3 unpack_rgb9e5(uint v) {
    const float scale = exp2(float(int(v >> 27u)) - 15.0 - 9.0);
    return float3(float(v & 511u), float((v >> 9u) & 511u), float((v >> 18u) & 511u)) * scale;
}

#if JAGE_CLIPMAP_HIT
#ifndef JAGE_CLIPMAP_BOUNCE
#define JAGE_CLIPMAP_BOUNCE true
#endif
// The includer imports bindless and bindless_volume and includes bindless_ops.slang first: the float textures come from the 3D table.
Texture3D<uint4> gAttr;

// source: own, manual 15 "Scene clipmap"
float4 march_float(uint texture, uint level, int3 cell) { return bindless_3d_load(texture, int4(march_cell_texel(level, cell), 0)); }
// source: own, manual 15 "Scene clipmap"
uint march_reach(uint level, int3 cell) {
    const uint4 b = unpack_bytes(march_float(gFrame.tex.x, level, cell));
    return b.x | (b.y << 8u) | (b.z << 16u) | (b.w << 24u);
}

// the bounce irradiance over pi a cell's published pair gives a surface of normal `n`; 0 where the cell holds none
// source: own, manual 15 "Scene clipmap"
float3 bounce_irradiance(uint level, int3 cell, float3 n) {
    const float4 dir = march_float(gFrame.light.z, level, cell);
    if (dir.a < 0.5) return float3(0.0, 0.0, 0.0);
    const float3 m = march_float(gFrame.tex.w, level, cell).rgb;
    return max(m * (1.0 + 2.0 * dot(dir.xyz * 2.0 - 1.0, n)), float3(0.0, 0.0, 0.0));
}

// a cell's emission towards a ray of direction `dir` that enters through the face `face`: all of it without a side, none from behind its side
// source: own, manual 15 "Scene clipmap"
float3 emission_towards(uint4 attr, float3 dir, float3 face) {
    if ((attr.w & 2u) != 0u) {
        const float3 side = octahedral_unit(float2(float((attr.w >> 2u) & 4095u), float((attr.w >> 14u) & 4095u)) / 4095.0);
        if (dot(side, -dir) <= 0.0 || dot(side, face) < -0.5) return float3(0.0, 0.0, 0.0);
    }
    return unpack_rgb9e5(attr.z);
}

// whether the light of the free voxel's cell lies on the free voxel's side of the surface
// source: own, manual 15 "Scene clipmap"
bool same_side(uint level, int3 free, uint reach) {
    if ((reach & (1u << 31u)) == 0u || (reach & (1u << 29u)) != 0u) return false;
    const int3 cell = floor_div2(free);
    const int3 o = origin_voxel(cell, int((reach >> 26u) & 7u));
    const int3 delta = free - o;
    const int differing = abs(delta.x) + abs(delta.y) + abs(delta.z);
    if (differing <= 1) return true;
    // an edge or a corner apart: a free voxel between the two joins them
    for (int m = 1; m < 7; ++m) {
        const int3 step = int3((m & 1) != 0 ? delta.x : 0, (m & 2) != 0 ? delta.y : 0, (m & 4) != 0 ? delta.z : 0);
        if (all(step == delta) || all(step == int3(0, 0, 0))) continue;
        if (sdf_at(level, o + step) != 0u) return true;
    }
    return false;
}

#if JAGE_CLIPMAP_PARTS
Texture3D<uint> gParts;                      // per cell the shares of its bounce (parts_of)
static float2 sParts = float2(0.0, 0.0);     // the luminance of the last hit's radiance that came from the sun and from the sky
#endif

// source: ramamoorthi2001, pharr2023-transmittance, own, manual 15 "Scene clipmap"
float3 surface_radiance(uint level, int3 cf, float3 n, float3 albedo, float3 emitted) {
    float3 lit = float3(0.0, 0.0, 0.0);
    const bool lit_cell = cell_lit(level, cf);
    if (gFrame.tex.z != 0u && lit_cell) {
        const float4 direct = march_float(gFrame.tex.z, level, cf);
        const uint code = uint(direct.a + 0.5);
        if ((code & 1u) != 0u && gFrame.misc.y != 0u) {
            float transmission = 1.0;
            if (gFrame.fog_layer.x > 0.0) {
                // Clipmap origins are world voxels before camera rebasing. A cell spans two voxels.
                const float y = float(gFrame.level[level].origin.y + 2 * cf.y + 1) * gFrame.level[level].place.w;
                transmission = exp(-gFrame.fog_layer.x * exp(-max(y + gFrame.fog_layer.z, 0.0) / gFrame.fog_layer.y));
            }
            lit += gFrame.sun_color.rgb * saturate(dot(n, gFrame.sun_dir.xyz)) * transmission;
        }
#if JAGE_CLIPMAP_PARTS
        sParts.x = luma(albedo * lit);
#endif
        const float3 towards = octahedral_unit(float2(float((code >> 1u) & 31u), float((code >> 6u) & 31u)) / 31.0);
        lit += direct.rgb * saturate(dot(n, towards));
    }
    float3 sky = float3(0.0, 0.0, 0.0);
    if (gFrame.tex.y != 0u && cell_traced(level, cf)) {
        const float4 l1 = march_float(gFrame.tex.y, level, cf);
        if (l1.x >= 0.0) sky = sky_irradiance(n) * saturate(0.282095 * l1.x + 0.325735 * dot(l1.yzw, n));
    }
    float3 bounce = float3(0.0, 0.0, 0.0);
    if (JAGE_CLIPMAP_BOUNCE && gFrame.tex.w != 0u && lit_cell) bounce = bounce_irradiance(level, cf, n);
#if JAGE_CLIPMAP_PARTS
    const float3 least = min(albedo, float3(0.9, 0.9, 0.9));
    sParts += parts_of(gParts.Load(int4(march_cell_texel(level, cf), 0))) * luma(least * bounce) + float2(0.0, luma(least * sky));
#endif
    return albedo * lit + min(albedo, float3(0.9, 0.9, 0.9)) * (sky + bounce) + emitted;
}

#if JAGE_CLIPMAP_BOXES
// source: own, manual 15 "Scene clipmap"
float3 box_radiance(uint b, float3 point, float3 n) {
    const float3 albedo = gBoxes[b * kBoxStride + 4u].rgb;
    const float3 emitted = gBoxes[b * kBoxStride + 5u].rgb;
    for (uint level = 0u; level < gFrame.dims.z; ++level) {
        const ClipmapLevelGpu l = gFrame.level[level];
        const int3 cell = int3(floor((point - l.place.xyz) / (2.0 * l.place.w)));
        if (!cell_traced(level, cell)) continue;
        const uint reach = march_reach(level, cell);
        if ((reach & (1u << 31u)) != 0u && (reach & (1u << 29u)) == 0u) return surface_radiance(level, cell, n, albedo, emitted);
    }
    const float3 sky = min(albedo, float3(0.9, 0.9, 0.9)) * sky_irradiance(n);
#if JAGE_CLIPMAP_PARTS
    sParts.y = luma(sky);
#endif
    return emitted + sky;
}

// the nearest box a ray of unit direction enters before `limit` metres (all when negative); with `cellSize` the boxes near a cell alone,
// without `enclosing` no box the start lies in, which is the receiver's own
float box_before(float3 from, float3 dir, float limit, float cellSize, out uint nearest, out float3 normal, bool enclosing = true, bool emittersOnly = false) {
    // source: own, manual 15 "Scene clipmap"
    nearest = 0u;
    normal = -dir;
    float distance = -1.0;
    for (uint b = 0u; b < gFrame.misc.x; ++b) {
        if (emittersOnly && gBoxes[b * kBoxStride + 5u].w <= 0.0) continue;
        const float4 cr = gBoxes[b * kBoxStride];
        const float reach = max(3.0 * cr.w + cellSize, gBoxes[b * kBoxStride + 5u].w);
        if (cellSize > 0.0 && dot(cr.xyz - from, cr.xyz - from) > reach * reach) continue;
        const float3 beside = cross(cr.xyz - from, dir);
        if (dot(beside, beside) > cr.w * cr.w) continue;
        float3 n;
        const float t = box_entry_normal(from, dir, b, n);
        if (t < 0.0 || (!enclosing && t == 0.0) || (limit >= 0.0 && t >= limit) || (distance >= 0.0 && t >= distance)) continue;
        distance = t;
        nearest = b;
        normal = n;
    }
    return distance;
}
#endif

// The solid voxel the ray entered: a line's step across an edge or a corner may pass a solid voxel and end in the one behind it.
// source: own, manual 15 "Scene clipmap"
int3 entered_voxel(ClipmapHit h, float3 dir) {
    const int3 delta = h.solid - h.free;
    if (!h.has_free || abs(delta.x) + abs(delta.y) + abs(delta.z) < 2) return h.solid;
    const float3 size = abs(dir) * float3(abs(delta));
    int3 best = h.solid;
    float largest = 0.0;
    for (int m = 1; m < 7; ++m) {
        const int3 part = int3((m & 1) != 0 ? delta.x : 0, (m & 2) != 0 ? delta.y : 0, (m & 4) != 0 ? delta.z : 0);
        const bool face = m == 1 || m == 2 || m == 4;  // one across a face comes before one across an edge
        const float along = dot(size, float3(abs(part))) + (face ? 2.0 : 0.0);
        if (along <= largest || all(part == delta) || sdf_at(h.level, h.free + part) != 0u) continue;
        best = h.free + part;
        largest = along;
    }
    return best;
}

// source: own, manual 15 "Scene clipmap"
bool cell_answers(uint level, int3 cell) { return cell_traced(level, cell) && (gFrame.tex.z == 0u || cell_lit(level, cell)); }
// The cell whose light a hit takes: its own, and while its level has not traced and lit it the next coarser one's on the same side.
// source: own, manual 15 "Scene clipmap"
void answering_cell(inout uint level, inout int3 cell, int3 free, float3 dir, float metres) {
    if (cell_answers(level, cell)) return;
    const float3 back = -dir / max(abs(dir.x), max(abs(dir.y), abs(dir.z)));
    const float pace = length(back);
    for (uint l = level + 1u; l < gFrame.dims.z; ++l) {
        free = floor_div2(gFrame.level[l - 1u].origin.xyz + free) - gFrame.level[l].origin.xyz;
        // the coarse voxel beside a surface is solid more often than not: back along the ray, up to its start, lies the open it came through
        for (int s = 0; s < 3 && float(s) * pace * gFrame.level[l].place.w <= metres; ++s) {
            const int3 v = free + int3(round(back * float(s))), at = floor_div2(v);
            if (!cell_answers(l, at) || sdf_at(l, v) == 0u || !same_side(l, v, march_reach(l, at))) continue;
            level = l;
            cell = at;
            return;
        }
    }
}

// The radiance a ray of unit direction `dir` reads at a hit: material from the solid voxel's cell, light from the free voxel's.
// source: own, manual 15 "Scene clipmap"
float3 clipmap_hit_radiance(ClipmapHit h, float3 dir, bool held = false) {
    h.solid = entered_voxel(h, dir);
    const uint4 attr = gAttr.Load(int4(march_cell_texel(h.level, floor_div2(h.solid)), 0));
    if ((attr.w & 1u) == 0u) return float3(0.0, 0.0, 0.0);
    float3 emitted = emission_towards(attr, dir, h.has_free ? normalize(float3(h.free - h.solid)) : float3(0.0, 0.0, 0.0));
    if (!h.has_free) return emitted;
    const int3 cf = floor_div2(h.free);
    if (!same_side(h.level, h.free, march_reach(h.level, cf))) return emitted;
    float3 albedo = float3(float(attr.x & 255u), float((attr.x >> 8u) & 255u), float((attr.x >> 16u) & 255u)) / 255.0;
    float3 n = octahedral_normal(attr.y);
    const uint faces = attr.w >> 26u;
    // faces that look opposite ways along an axis leave the cell no normal: the hit takes the side the ray came from
    if ((faces & (faces >> 1u) & 21u) != 0u || dot(n, -dir) <= 0.1) {
        const float3 back = float3(h.free - h.solid);
        n = dot(back, back) > 0.0 ? normalize(back) : -dir;
    }
    // the lying snow (manual 38, "Lying snow") on the mean over its relief, which a cell is too wide to show; bit 24 is clear where the surface refuses it
    if (gFrame.snow.x > 0.0 && (attr.x & (1u << 24u)) != 0u) {
        const float y = float(gFrame.level[h.level].origin.y + 2 * cf.y + 1) * gFrame.level[h.level].place.w;
        const float cover = relief_cover(snow_share(gFrame.snow, gFrame.snow_wind, y, snow_up(n, n, gFrame.snow_wind.xy)), 0.0, 0.0).x;
        albedo = lerp(albedo, kSnowColour, cover);
        emitted *= 1.0 - cover;
    }
    uint level = h.level;
    int3 cell = cf;
    if (!held) answering_cell(level, cell, h.free, dir, h.metres);
    return surface_radiance(level, cell, n, albedo, emitted);
}
#endif
