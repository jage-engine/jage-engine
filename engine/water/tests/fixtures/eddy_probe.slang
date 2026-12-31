// Test probes of water_surface.slang's eddy_wound as compiled: a pixel per sample point, the values in float32 before the RGBA16F target.
import feature;
import water_surface;

// param 0: the grid's corner (xy, metres) and step (z); param 1: vorticity (x, 1/s) and age (y, s)
float2 probe_point(FullscreenOut i) { return feature_param(0).xy + floor(i.position.xy) * feature_param(0).z; }
float2 wound(float2 p) {
    float2 dx = float2(1.0, 0.0), dy = float2(0.0, 1.0);
    return eddy_wound(p, feature_param(1).x, feature_param(1).y, dx, dy);
}

// the turn about the cell's centre: cross and dot of p - centre and its image - centre, |p - centre|, |image - p|
[shader("fragment")]
float4 fsSense(FullscreenOut i) : SV_Target0 {
    float2 p = probe_point(i), c = eddy_centre(p), d = p - c, e = wound(p) - c;
    return float4(d.x * e.y - d.y * e.x, dot(d, e), length(d), length(e + c - p));
}

// the seams: row y / 8 picks a border kEddyCell apart across 32 cells, the column and row y % 8 a point along it; points 1 mm apart across it
[shader("fragment")]
float4 fsSeam(FullscreenOut i) : SV_Target0 {
    float2 px = floor(i.position.xy);
    float span = 32.0 * kEddyCell;
    float border = kEddyCell * (floor(px.y / 8.0) - 16.0), t = -0.5 * span + (px.x * 8.0 + fmod(px.y, 8.0)) * (span / 2048.0);
    float2 a = float2(border - 5e-4, t), b = float2(border + 5e-4, t), c = float2(t, border - 5e-4), d = float2(t, border + 5e-4);
    float reach = max(max(length(wound(a) - a), length(wound(b) - b)), max(length(wound(c) - c), length(wound(d) - d)));
    return float4(length(wound(b) - wound(a)), length(wound(d) - wound(c)), reach, 1.0);
}

// the footprint eddy_wound returns for the unit steps: its Jacobian's columns (x, y: J e_x; z, w: J e_y)
[shader("fragment")]
float4 fsFootprint(FullscreenOut i) : SV_Target0 {
    float2 dx = float2(1.0, 0.0), dy = float2(0.0, 1.0);
    eddy_wound(probe_point(i), feature_param(1).x, feature_param(1).y, dx, dy);
    return float4(dx, dy);
}

// the same columns by central differences of the returned point, 1 mm either side
[shader("fragment")]
float4 fsDifference(FullscreenOut i) : SV_Target0 {
    float2 p = probe_point(i);
    const float h = 1e-3;
    return float4((wound(p + float2(h, 0.0)) - wound(p - float2(h, 0.0))) / (2.0 * h), (wound(p + float2(0.0, h)) - wound(p - float2(0.0, h))) / (2.0 * h));
}

// an analytic tilted parallel layer: U(s) = 0.75 (1 - tanh(s / 2)) along dir = (0.8, 0.6), vorticity = 0.375 / cosh^2(s / 2)
float2 layer_drifted(float2 p, float t) {
    float2 dir = float2(0.8, 0.6), side = float2(-dir.y, dir.x);
    float s = dot(side, p) * 0.5;
    float e = exp(-2.0 * abs(s));
    float th = (s >= 0.0 ? 1.0 : -1.0) * (1.0 - e) / (1.0 + e);
    return p - 0.75 * (1.0 - th) * dir * t;
}

// the footprint drift_footprint returns for unit steps in that parallel layer (x, y: J e_x; z, w: J e_y)
[shader("fragment")]
float4 fsDriftFootprint(FullscreenOut i) : SV_Target0 {
    float2 p = probe_point(i), dir = float2(0.8, 0.6), side = float2(-dir.y, dir.x);
    float s = dot(side, p) * 0.5;
    float e = exp(-abs(s));
    float inv_ch = 2.0 * e / (1.0 + e * e);
    float vorticity = 0.375 * inv_ch * inv_ch;
    float2 dx = float2(1.0, 0.0), dy = float2(0.0, 1.0);
    drift_footprint(dir, vorticity, feature_param(1).y, dx, dy);
    return float4(dx, dy);
}

// the same columns by central differences of x - v(x) t, 1 mm either side
[shader("fragment")]
float4 fsDriftDifference(FullscreenOut i) : SV_Target0 {
    float2 p = probe_point(i);
    const float h = 1e-3, t = feature_param(1).y;
    return float4((layer_drifted(p + float2(h, 0.0), t) - layer_drifted(p - float2(h, 0.0), t)) / (2.0 * h),
                  (layer_drifted(p + float2(0.0, h), t) - layer_drifted(p - float2(0.0, h), t)) / (2.0 * h));
}
