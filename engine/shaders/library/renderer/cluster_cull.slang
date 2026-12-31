// Forward+ light and reflection probe assignment: one thread per cluster, both lists written in index order.
import common;

RWStructuredBuffer<uint> gClusterLightsOut;
RWStructuredBuffer<uint> gClusterProbesOut;

// light_limit: lights per cluster (1..64); bit 31: main only, bit 30: share pass
struct CullPush { uint light_count; uint probe_count; uint rotation; uint light_limit; };
ConstantBuffer<CullPush> gPush;

// Pixel and depth to view coordinates (source: own, manual 15 "Camera math")
float3 unproject(float2 pixel, float view_depth) {
    // the view-space point at `view_depth`; an orthographic projection keeps x and y at every depth
    float2 ndc = float2(pixel.x / gCamera.viewport.x * 2.0 - 1.0, 1.0 - pixel.y / gCamera.viewport.y * 2.0);
    if (gCamera.projection[3][3] > 0.5) return float3(ndc.x / gCamera.projection[0][0], ndc.y / gCamera.projection[1][1], -view_depth);
    float tan_half = 1.0 / gCamera.projection[1][1];
    float aspect = gCamera.projection[1][1] / gCamera.projection[0][0];
    return float3(ndc.x * tan_half * aspect * view_depth, ndc.y * tan_half * view_depth, -view_depth);
}

float lamp_score(LightData light, float3 lo, float3 hi) {  // source: own, manual 15 "Light fold"
    if (light.direction_type.w < 0.5) return 0.0;
    float3 vp = mul(gCamera.view, float4(light.position_range.xyz, 1.0)).xyz;
    float3 delta = vp - clamp(vp, lo, hi);
    return lamp_reach(dot(delta, delta), light.position_range.w) / lamp_distance2(light.position_range.xyz);
}

// source: own, manual 15 "Light fold"
bool light_before(uint a, uint b, float score_a, float score_b) {
    LightData la = light_record(a), lb = light_record(b);
    bool da = la.direction_type.w < 0.5, db = lb.direction_type.w < 0.5;
    if (da != db) return da;
    if (score_a != score_b) return score_a > score_b;
    if (!da) {
        float3 ca = la.position_range.xyz - gCamera.position.xyz, cb = lb.position_range.xyz - gCamera.position.xyz;
        float xa = dot(ca, ca), xb = dot(cb, cb);
        if (xa != xb) return xa < xb;
    }
    if (la.color_intensity.w != lb.color_intensity.w) return la.color_intensity.w > lb.color_intensity.w;
    float va[13] = { la.position_range.x, la.position_range.y, la.position_range.z, la.position_range.w, la.direction_type.x, la.direction_type.y, la.direction_type.z, la.direction_type.w, la.color_intensity.x, la.color_intensity.y, la.color_intensity.z, la.spot.x, la.spot.y };
    float vb[13] = { lb.position_range.x, lb.position_range.y, lb.position_range.z, lb.position_range.w, lb.direction_type.x, lb.direction_type.y, lb.direction_type.z, lb.direction_type.w, lb.color_intensity.x, lb.color_intensity.y, lb.color_intensity.z, lb.spot.x, lb.spot.y };
    for (uint k = 0; k < 13u; ++k) if (va[k] != vb[k]) return va[k] < vb[k];
    uint ma = asuint(la.spot.z), mb = asuint(lb.spot.z);  // the layer mask, compared as bits
    if (ma != mb) return ma < mb;
    return a < b;
}

// the factor of a folded light's irradiance: the mean cosine over the hemisphere facing it (manual 15)
static const float kFoldCosine = 0.5;

// a dropped light's irradiance at the cluster's centre, without direction; shading interpolates between the centres
// source: lagarde2014, own, manual 15 "Light fold"
float3 fold_irradiance(LightData light, float3 lo, float3 hi) {
    float3 color = light.color_intensity.rgb * light.color_intensity.w * kFoldCosine;
    if (light.direction_type.w < 0.5) return color;
    float3 v = (lo + hi) * 0.5 - float3(gCamera.view[0].w, gCamera.view[1].w, gCamera.view[2].w);
    float3 w = v.x * gCamera.view[0].xyz + v.y * gCamera.view[1].xyz + v.z * gCamera.view[2].xyz;
    float3 to_light = light.position_range.xyz - w;
    float3 half_extent = (hi - lo) * 0.5;
    float reach = min(half_extent.x, min(half_extent.y, half_extent.z));
    float d2 = max(dot(to_light, to_light), reach * reach);  // a lamp at the centre lights the cluster's surfaces, not its centre
    float dist = sqrt(dot(to_light, to_light));
    float range = max(light.position_range.w, 1e-3);
    float q = d2 / (range * range);
    float window = saturate(1.0 - q * q);
    float shape = window * window;
    // a lamp shorter than the cluster: its window at the nearest reach times (range / h)^3, faded out from 0.75 h to h
    float h = max(length(half_extent), 1e-3);
    float qn = max(dist - h, 0.0) * max(dist - h, 0.0) / (range * range);
    float wn = saturate(1.0 - qn * qn);
    float share = min(range / h, 1.0);
    shape = max(shape, wn * wn * share * share * share * saturate(4.0 * (1.0 - range / h)));
    float falloff = shape / max(d2, 6.103515625e-5);
    if (light.direction_type.w > 1.5) {
        float3 l = to_light / max(dist, 1e-4);
        float cone = saturate((dot(-l, light.direction_type.xyz) - light.spot.x) / max(light.spot.y - light.spot.x, 1e-4));
        falloff *= cone * cone;
    }
    return color * falloff;
}

// a light the shadow atlas held no room for while the fold is on (spot.w -1): never listed, always folded
// source: own, manual 15 "Light fold"
bool folded_light(LightData light) { return light.spot.w < -0.5; }

// A centre serves the surrounding 27 lists. The next ring still samples one of those centres.
float nearby_cutoff(int3 cell, int3 grid, int radius) {  // source: own, manual 15 "Light fold"
    int3 start = max(cell - radius, int3(0)), end = min(cell + radius, grid - 1);
    float cutoff = 0.0;
    for (int z = start.z; z <= end.z; ++z) {
        for (int y = start.y; y <= end.y; ++y) {
            uint row = uint((z * grid.y + y) * grid.x);
            for (int x = start.x; x <= end.x; ++x) {
                cutoff = max(cutoff, asfloat(gClusterLightsOut[(row + uint(x)) * kClusterStride + (kClusterStride - 1u)]));
            }
        }
    }
    return cutoff;
}

void share_lamps(uint base, int3 cell, int3 grid, float3 lo, float3 hi) {  // source: own, manual 15 "Light fold"
    float cutoff = nearby_cutoff(cell, grid, 1);
    if (cutoff == 0.0 && nearby_cutoff(cell, grid, 2) == 0.0) return;
    uint flags = gClusterLightsOut[base] | kClusterShareBit;
    uint f = base + 1u + kMaxLightsPerCluster;
    float3 fold = asfloat(uint3(gClusterLightsOut[f], gClusterLightsOut[f + 1u], gClusterLightsOut[f + 2u]));
    // Sum in selection order before restoring table order for the forward pass.
    for (uint j = 0u; j < (flags & 0xFFFFu) && cutoff > 0.0; ++j) {
        uint index = gClusterLightsOut[base + 1u + j];
        LightData light = light_record(index);
        if (light.direction_type.w >= 0.5) {
            float3 vp = mul(gCamera.view, float4(light.position_range.xyz, 1.0)).xyz;
            float3 delta = vp - (lo + hi) * 0.5;
            float r = light.position_range.w;
            float reach = lamp_reach(dot(delta, delta), r);
            float kept = lamp_share(lamp_distance2(light.position_range.xyz), reach, cutoff);
            fold += (1.0 - kept) * fold_irradiance(light, lo, hi);
        }
        uint k = j;
        while (k > 0u && gClusterLightsOut[base + k] > index) {
            gClusterLightsOut[base + 1u + k] = gClusterLightsOut[base + k];
            --k;
        }
        gClusterLightsOut[base + 1u + k] = index;
    }
    gClusterLightsOut[f] = asuint(fold.r);
    gClusterLightsOut[f + 1u] = asuint(fold.g);
    gClusterLightsOut[f + 2u] = asuint(fold.b);
    gClusterLightsOut[f + 3u] = asuint(cutoff);
    gClusterLightsOut[base] = any(fold > 0.0) ? flags | kClusterFoldBit : flags;
}

// source: olsson2012, own, manual 15 "Light fold"
void cull<let FOLD : bool>(uint3 id) {
    uint gx = uint(gCamera.cluster.x), gy = uint(gCamera.cluster.y), gz = uint(gCamera.cluster.z);
    uint cluster = id.x;
    if (cluster >= gx * gy * gz) return;
    uint cx = cluster % gx, cy = (cluster / gx) % gy, cz = cluster / (gx * gy);
    float near = gCamera.viewport.z, far = gCamera.viewport.w;
    float z0 = near * pow(far / near, float(cz) / float(gz));
    float z1 = near * pow(far / near, float(cz + 1) / float(gz));
    float2 p0 = float2(float(cx) / float(gx) * gCamera.viewport.x, float(cy) / float(gy) * gCamera.viewport.y);
    float2 p1 = float2(float(cx + 1) / float(gx) * gCamera.viewport.x, float(cy + 1) / float(gy) * gCamera.viewport.y);
    if (gCamera.cluster.w > 0.0) { p0 -= gCamera.cluster.w; p1 += gCamera.cluster.w; }  // the temporal method's pad: a jittered fragment finds its true place's lights
    float3 a = unproject(p0, z0), b = unproject(p1, z0), c = unproject(p0, z1), d = unproject(p1, z1);
    float3 lo = min(min(a, b), min(c, d)), hi = max(max(a, b), max(c, d));
    uint base = cluster * kClusterStride;
    if (FOLD && (gPush.light_limit & kClusterShareBit) != 0u) {
        share_lamps(base, int3(cx, cy, cz), int3(gx, gy, gz), lo, hi);
        return;
    }
    float omitted = 0.0;
    uint count = 0;
    // the main light never counts against the limit (the specialised Lit variants shade it outside the cluster loop)
    uint limit = min(gPush.light_limit & 0xFFFFu, kMaxLightsPerCluster);
    bool main_only = (gPush.light_limit & 0x80000000u) != 0u;
    uint others = 0;
    bool over = false;  // more lights than the limit (or than a cluster list holds) reach this cluster
    float3 fold = float3(0.0, 0.0, 0.0);
    for (uint i = 0; i < gPush.light_count && count < kMaxLightsPerCluster; ++i) {
        bool is_main = i + 1u == gCamera.main_light;
        if (!FOLD && !is_main && main_only) continue;
        LightData light = light_record(i);
        bool inside = light.direction_type.w < 0.5;  // directional: everywhere
        if (!inside) {
            float3 vp = mul(gCamera.view, float4(light.position_range.xyz, 1.0)).xyz;
            float r = light.position_range.w;
            float3 closest = clamp(vp, lo, hi);
            float3 delta = closest - vp;
            inside = dot(delta, delta) <= r * r;
        }
        if (!inside) continue;
        if (FOLD && !is_main && (main_only || folded_light(light))) { fold += fold_irradiance(light, lo, hi); continue; }
        if (!is_main && others >= limit) { over = true; break; }
        gClusterLightsOut[base + 1 + count] = i; ++count; if (!is_main) ++others;
    }
    if (over || (count == kMaxLightsPerCluster && gPush.light_count > kMaxLightsPerCluster)) {
        // the cap drops lights: keep the main light and the most important others, written in table order
        uint sel[kMaxLightsPerCluster];
        float scores[kMaxLightsPerCluster];
        uint chosen = 0;
        bool has_main = false;
        uint main_index = 0;
        uint room = gCamera.main_light != 0u ? min(limit, kMaxLightsPerCluster - 1u) : limit;  // a slot stays free for the main light
        fold = float3(0.0, 0.0, 0.0);
        for (uint i = 0; i < gPush.light_count; ++i) {
            bool is_main = i + 1u == gCamera.main_light;
            if (!FOLD && !is_main && main_only) continue;
            LightData light = light_record(i);
            bool inside = light.direction_type.w < 0.5;
            if (!inside) {
                float3 vp = mul(gCamera.view, float4(light.position_range.xyz, 1.0)).xyz;
                float r = light.position_range.w;
                float3 closest = clamp(vp, lo, hi);
                float3 delta = closest - vp;
                inside = dot(delta, delta) <= r * r;
            }
            if (!inside) continue;
            if (is_main) { has_main = true; main_index = i; continue; }
            if (FOLD && (main_only || folded_light(light))) { fold += fold_irradiance(light, lo, hi); continue; }
            float score = FOLD ? lamp_score(light, lo, hi) : 0.0;
            uint pos = chosen;
            while (pos > 0u && light_before(i, sel[pos - 1u], score, scores[pos - 1u])) --pos;
            if (chosen == room && FOLD) {
                omitted = max(omitted, pos == room ? score : scores[room - 1u]);
                fold += fold_irradiance(light_record(pos == room ? i : sel[room - 1u]), lo, hi);
            }
            if (pos == room) continue;
            uint last = min(chosen, room - 1u);
            for (uint k = last; k > pos; --k) { sel[k] = sel[k - 1u]; scores[k] = scores[k - 1u]; }
            sel[pos] = i;
            scores[pos] = score;
            chosen = min(chosen + 1u, room);
        }
        if (has_main) { sel[chosen] = main_index; ++chosen; }
        for (uint a = 1u; a < chosen && omitted == 0.0; ++a) {
            uint v = sel[a];
            uint b = a;
            while (b > 0u && sel[b - 1u] > v) { sel[b] = sel[b - 1u]; --b; }
            sel[b] = v;
        }
        count = chosen;
        for (uint k = 0; k < chosen; ++k) gClusterLightsOut[base + 1 + k] = sel[k];
    }
    for (uint k = count; k < kMaxLightsPerCluster; ++k) gClusterLightsOut[base + 1u + k] = 0u;
    uint f = base + 1u + kMaxLightsPerCluster;
    if (FOLD && any(fold > 0.0)) {
        gClusterLightsOut[f] = asuint(fold.r); gClusterLightsOut[f + 1u] = asuint(fold.g); gClusterLightsOut[f + 2u] = asuint(fold.b);
        count |= kClusterFoldBit;
    } else {
        gClusterLightsOut[f] = 0u; gClusterLightsOut[f + 1u] = 0u; gClusterLightsOut[f + 2u] = 0u;
    }
    gClusterLightsOut[f + 3u] = 0u;
    gClusterLightsOut[f + 4u] = asuint(omitted);
    gClusterLightsOut[base] = count;
    uint probe_base = cluster * (kMaxProbesPerCluster + 1);
    uint probes = 0;
    for (uint k = 0; k < gPush.probe_count && probes < kMaxProbesPerCluster; ++k) {
        ProbeData p = gProbes[k];
        float3 centre = (p.box_min.xyz + p.box_max.xyz) * 0.5;
        float3 extents = (p.box_max.xyz - p.box_min.xyz) * 0.5;
        float4 q = gPush.rotation != 0u || p.box_min.w < 0.0 ? float4(-p.rotation.xyz, p.rotation.w) : float4(0.0, 0.0, 0.0, 1.0);  // the probe's rotation (the record holds its inverse)
        float3 vlo = float3(1e30, 1e30, 1e30), vhi = float3(-1e30, -1e30, -1e30);
        for (uint c = 0; c < 8u; ++c) {
            float3 corner = extents * float3(float(((c << 1u) & 2u)) - 1.0, float(c & 2u) - 1.0, float(((c >> 1u) & 2u)) - 1.0);
            float3 w = rotate_by_quat(q, corner) + centre;
            float3 v = mul(gCamera.view, float4(w, 1.0)).xyz;
            vlo = min(vlo, v); vhi = max(vhi, v);
        }
        if (all(vlo <= hi) && all(vhi >= lo)) { gClusterProbesOut[probe_base + 1 + probes] = k; ++probes; }
    }
    for (uint k = probes; k < kMaxProbesPerCluster; ++k) gClusterProbesOut[probe_base + 1u + k] = 0u;
    gClusterProbesOut[probe_base] = probes;
}

// source: own, manual 15 "Light fold"
[shader("compute")]
[numthreads(64, 1, 1)]
void csMain(uint3 id : SV_DispatchThreadID) { cull<false>(id); }

// the fold variant: a frame that drops a light (cap, Disabled, no atlas tile) folds its irradiance into the cluster
// source: own, manual 15 "Light fold"
[shader("compute")]
[numthreads(64, 1, 1)]
void csFold(uint3 id : SV_DispatchThreadID) { cull<true>(id); }
