// source: own, manual 15 "Depth"
#ifndef JAGE_CAMERA_DEPTH
#define JAGE_CAMERA_DEPTH

#if JAGE_REVERSED_CAMERA_DEPTH
static const bool kCameraReversed = true;
#else
static const bool kCameraReversed = false;
#endif

#if JAGE_TARGET_WGSL
#define CAMERA_DEPTH_BEHIND SV_Depth
#elif JAGE_REVERSED_CAMERA_DEPTH
#define CAMERA_DEPTH_BEHIND SV_DepthLessEqual
#else
#define CAMERA_DEPTH_BEHIND SV_DepthGreaterEqual
#endif

float camera_near(bool rev) { return rev ? 1.0 : 0.0; }
float camera_sky(bool rev) { return rev ? 0.0 : 1.0; }
float camera_bias(float away, bool rev) { return rev ? -away : away; }
float camera_nearer(float a, float b, bool rev) { return rev ? max(a, b) : min(a, b); }
float camera_farther(float a, float b, bool rev) { return rev ? min(a, b) : max(a, b); }
bool camera_behind(float a, float b, float margin, bool rev) { return rev ? a + margin < b : a - margin > b; }
bool camera_inside_near(float4 clip, bool rev) { return rev ? clip.z <= clip.w : clip.z >= 0.0; }
float camera_inside_far(float4 clip, bool rev) { return rev ? max(clip.z, clip.w * 1.0e-20) : min(clip.z, clip.w * 0.99999988); }
float camera_clip_depth(float4 clip) { return saturate(clip.z / clip.w); }
float camera_project(float4x4 p, float distance_m) {
    return (p[2][3] - p[2][2] * distance_m) / (p[3][3] - p[3][2] * distance_m);
}
float camera_project_rows(float4 rows, float z) {
    return saturate((rows.x * z + rows.y) / (rows.z * z + rows.w));
}
float camera_eye_distance(float z, float n, float f, bool ortho, bool rev) {
    if (rev) return ortho ? f - z * (f - n) : n * f / (n + z * (f - n));
    return ortho ? n + z * (f - n) : n * f / (f - z * (f - n));
}
float camera_pick_distance(float4 clip, float start, float span) {
    return (kCameraReversed ? span < 0.0 : span > 0.0) ? start + clip.z * span : clip.w;
}
float4x4 camera_graph_projection(float4x4 matrix_in, bool rev) {
    if (rev) matrix_in[2] = matrix_in[3] - matrix_in[2];
    return matrix_in;
}
float camera_graph_depth(float eye, float4 params) { return (1.0 / eye - params.w) / params.z; }
float camera_farthest_sample(float low, float high, bool rev) { return rev ? low : high; }
uint camera_far_plane(uint2 planes, bool rev) { return rev ? planes.x : planes.y; }
float camera_near_seed(bool rev) { return rev ? -3.0e38 : 3.0e38; }
float camera_far_seed(bool rev) { return rev ? 3.0e38 : -3.0e38; }
float camera_occluder_bound(float z, float extent, bool rev) { return z + camera_bias(extent, rev); }
bool camera_reached(float z, float farthest, float margin, bool rev) {
    return rev ? z + margin >= farthest : z - margin <= farthest;
}
uint camera_reach_word(float z, bool rev) { return rev ? (z > 0.0 ? asuint(z) : 0x80000000u) : asuint(max(z, 1.0e-30)); }
bool camera_slice_ends_past(float z0, float z1, float z) { return (z1 - z) * (z1 - z0) > 0.0; }
bool camera_is_sky(float z, bool rev) { return rev ? z <= 0.0 : z >= 1.0; }

#endif
