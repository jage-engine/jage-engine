// source: own, manual 15 "Scene clipmap"
// A ray the screen lost, continued through the scene clipmap and the moving boxes (manual 15, "Scene clipmap"); after scene_clipmap_march.slang.
static const uint kWorldHit = 1u, kWorldEscaped = 2u, kWorldUnresolved = 3u;
struct WorldRay { uint outcome; float metres; float3 radiance; };

// whether the cell before a hit holds light for its side of the surface; else a free voxel beside it whose cell does takes its place
bool hit_has_light(inout ClipmapHit h, float3 dir) {
    const uint4 attr = gAttr.Load(int4(march_cell_texel(h.level, floor_div2(h.solid)), 0));
    if ((attr.w & 1u) == 0u) return false;
    const float3 n = octahedral_normal(attr.y);
    const int voxels = n_voxels();
    for (int k = 0; k < 5; ++k) {
        const int3 free = k == 0 ? h.free : k < 3 ? h.solid - int3(round(dir * float(k + 1))) : h.solid + int3(round((dot(n, dir) > 0.0 ? -n : n) * float(k - 1)));
        if ((k == 0 && !h.has_free) || any(free < 0) || any(free >= voxels) || sdf_at(h.level, free) == 0u || !same_side(h.level, free, march_reach(h.level, floor_div2(free)))) continue;
        h.free = free;
        h.has_free = true;
        return true;
    }
    return false;
}

// `p`, `last` relative to the clipmap's anchor: the surface and the last point known free, `eye` the way from p to the camera; `metres` counts from p
WorldRay world_ray(float3 p, float3 normal, float3 dir, float3 eye, float3 last, int steps) {
    WorldRay r;
    r.outcome = kWorldUnresolved; r.metres = 0.0; r.radiance = float3(0.0, 0.0, 0.0);
    for (uint level = 0u; level < gFrame.dims.z; ++level) {
        const float4 place = gFrame.level[level].place;
        const int3 lo = gFrame.valid_lo[level].xyz * 2, hi = gFrame.valid_hi[level].xyz * 2;
        int3 start = int3(floor((last - place.xyz) / place.w));
        if (any(start < lo) || any(start >= hi)) continue;
        // a free voxel at the last point, back along the ray, or a voxel over the surface
        const float back = max(0.0, dot(last - p, dir));
        float3 from = last;
        bool free = false;
        for (int j = 0; j < 8 && !free; ++j) {
            from = j == 7 && back <= 3.0 * place.w ? p + normal * place.w : last - dir * min(back, float(j) * 0.5 * place.w);
            start = int3(floor((from - place.xyz) / place.w));
            free = all(start >= lo) && all(start < hi) && sdf_at(level, start) != 0u;
        }
        const bool crowded = !free && back <= 3.0 * place.w;  // no voxel over the surface is free: the ray starts where its line to the camera leaves them
        for (int j = 1; j <= 6 && crowded && !free; ++j) {
            from = p + eye * min(1.0, float(j) * place.w / length(eye));
            start = int3(floor((from - place.xyz) / place.w));
            free = all(start >= lo) && all(start < hi) && sdf_at(level, start) != 0u;
        }
        if (!free) {
            if (crowded) return r;
            // the ray stands at the wall it grazes
            ClipmapHit wall;
            wall.metres = 0.0; wall.level = level; wall.solid = int3(floor((last - place.xyz) / place.w)); wall.free = wall.solid; wall.has_free = false;
            if (hit_has_light(wall, dir)) { r.outcome = kWorldHit; r.metres = back; r.radiance = clipmap_hit_radiance(wall, dir); }
            return r;
        }
        float cleared;
        const int3 step = int3(round(dir * (1024.0 / max(max(abs(dir.x), abs(dir.y)), abs(dir.z)))));
        ClipmapHit hit = march_budget(level, start, step, -1.0, true, steps, steps / 3, true, cleared);
        uint nearest;
        float3 face;
        const float offset = dot(from - p, dir);
        const float box = box_before(from, dir, jage_gi_box_limit(hit.metres, cleared), 0.0, nearest, face, false);
        if (box > 0.0) {
            r.outcome = kWorldHit; r.metres = max(offset + box, 0.0);
            r.radiance = box_radiance(nearest, from + dir * box, face);
        } else if (hit.metres >= 0.0 && (crowded || offset + hit.metres > 2.0 * gFrame.level[hit.level].place.w) && hit_has_light(hit, dir)) {  // nearer cells are the surface's own
            r.outcome = kWorldHit; r.metres = max(offset + hit.metres, 0.0);
            r.radiance = clipmap_hit_radiance(hit, dir);
        } else if (hit.metres == kMarchEscaped) {
            r.outcome = kWorldEscaped;
        }
        return r;
    }
    // free past the outermost window's edge, where a march would have ended as escaped; inside it a part not yet filled tells nothing
    const float4 outer = gFrame.level[gFrame.dims.z - 1u].place;
    const int3 at = int3(floor((last - outer.xyz) / outer.w));
    if (any(at < 0) || any(at >= n_voxels())) r.outcome = kWorldEscaped;
    return r;
}
