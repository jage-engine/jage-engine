// source: own, manual 15 "Reading a frame"
module jage_gi_geometry;

// the ray came to the surface from its front: its origin lies clearly over the surface's plane, its last free point at most a pixel under it
public bool jage_gi_front(float3 normal, float3 direction, float3 origin, float3 last, float z, float pixel) {
    return dot(normal, direction) < -0.1 && dot(normal, origin) > max(0.002, 0.0015 * z) && dot(normal, last) > -min(pixel, 0.04);
}

public float3 jage_gi_start(float3 p, float3 normal, float3 dir, float3 last, float voxel, int attempt) {
    float distanceLeft = max(0.0, dot(last - p, dir));
    return attempt == 7 ? p + normal * voxel : last - dir * min(distanceLeft, float(attempt) * 0.5 * voxel);
}

public float jage_gi_box_limit(float hit, float cleared) {
    return hit < -1.5 ? cleared : hit;
}
