// The local lights a cell of the scene clipmap sees (manual 15, "Scene clipmap"); included after scene_clipmap_march.slang with its boxes.
StructuredBuffer<float4> gLights;  // per light: position (frame anchor metres) and range, colour, a spot's axis and outer cosine, its inner cosine

// the windowed inverse square and the spot cone of common.slang's punctual_attenuation
// source: lagarde2014, own, manual 15 "Scene clipmap"
float light_falloff(uint i, float3 l, float d2) {
    const float range = gLights[i * 4u].w;
    const float q = d2 / max(range * range, 1e-6);
    const float window = saturate(1.0 - q * q);
    float falloff = window * window / max(d2, 6.103515625e-5);
    const float4 axis = gLights[i * 4u + 2u];
    if (axis.w > -1.5) {
        const float cone = saturate((dot(-l, axis.xyz) - axis.w) / max(gLights[i * 4u + 3u].x - axis.w, 1e-4));
        falloff *= cone * cone;
    }
    return falloff;
}

// source: own, manual 15 "Scene clipmap"
void sample_wall(uint i, uint level, int3 o, float3 to, float dist, inout float3 toward, inout float falloff) {
    // At clearance two the far face of a free cell can touch a solid on each axis.
    const int3 back = 1 - 2 * (o & 1);
    const int3 across = o + 2 * back;
    const int3 lo = gFrame.derived_lo[level].xyz, hi = gFrame.derived_hi[level].xyz;
    const float3 side = float3(
        across.x >= lo.x && across.x < hi.x && sdf_at(level, int3(across.x, o.y, o.z)) == 0u ? float(back.x) : 0.0,
        across.y >= lo.y && across.y < hi.y && sdf_at(level, int3(o.x, across.y, o.z)) == 0u ? float(back.y) : 0.0,
        across.z >= lo.z && across.z < hi.z && sdf_at(level, int3(o.x, o.y, across.z)) == 0u ? float(back.z) : 0.0);
    const float count = dot(side, side);
    if (count == 0.0) return;
    const float v = gFrame.level[level].place.w;
    const float gap = -dot(to, side) / count;
    // Limit the wall distance in world space even where the grid grows coarse.
    const float span = min(v, 2.0 * gFrame.level[0].place.w);
    const float separation = 1.5 * v + gap;
    if (separation >= 3.0 * span) return;
    // Near grazing incidence sample the part of the face nearest the lamp.
    const float3 centre = to - 0.5 * v * float3(back);
    const float3 tangent = centre * (1.0 - abs(side));
    const float3 inset = clamp(tangent, -v, v) * (1.0 - smoothstep(0.0, v, gap));
    const float3 delta = centre - inset - v * side / count;
    const float weight = (1.0 - smoothstep(2.0 * v, 3.0 * v, dist))
                       * (1.0 - smoothstep(2.0 * span, 3.0 * span, separation));
    const float r2 = dot(delta, delta);
    const float3 dir = delta * rsqrt(max(r2, 1e-8));
    const float wall = light_falloff(i, dir, max(r2, 0.75 * v * v));
    const float3 flux = lerp(toward * falloff, dir * wall, weight);
    falloff = length(flux);
    toward = flux / max(falloff, 1e-8);
}

// whether a dynamic box near the cell stands in the way within `limit` metres (negative: no limit), as the trace tests them
// source: own, manual 15 "Scene clipmap"
bool boxed(float3 from, float3 dir, float limit, float voxel) {
    for (uint b = 0u; b < shadow_boxes(); ++b) {
        const float4 cr = gBoxes[b * kBoxStride];
        if (length(cr.xyz - from) >= cr.w * 3.0 + voxel * 2.0) continue;
        const float t = box_entry(from, dir, b);
        if (t >= 0.0 && (limit < 0.0 || t < limit)) return true;
    }
    return false;
}

// what of light i's colour reaches a cell's origin voxel `o`, and the direction towards it; 0 where something stands in between
// source: lagarde2014, own, manual 15 "Scene clipmap"
float lamp_light(uint i, uint level, int3 o, float3 from, uint clearance, out float3 toward) {
    toward = float3(0.0, 0.0, 0.0);
    const float3 to = gLights[i * 4u].xyz - from;
    const float d2 = dot(to, to);
    const float major = max(abs(to.x), max(abs(to.y), abs(to.z)));
    const float dist = sqrt(d2);
    bool visible = true;
    if (major > 0.0) {
        const int3 d = int3(round(to / major * 1024.0));
        toward = to / dist;
        visible = march(level, o, d, dist).metres < 0.0 && !boxed(from, toward, dist, gFrame.level[level].place.w);
    }
    if (!visible) {
        toward = float3(0.0, 0.0, 0.0);
        return 0.0;
    }
    float falloff = major > 0.0 ? light_falloff(i, toward, d2) : 0.0;
    if (clearance == 2u && dist < 3.0 * gFrame.level[level].place.w && gLights[i * 4u + 2u].w <= -1.5)
        sample_wall(i, level, o, to, dist, toward, falloff);
    return falloff;
}
