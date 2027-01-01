// source: own, manual 15 "Occlusion culling"
// The occlusion prepass and its culled view (manual 15): fragments that read nothing but their position.

// The occlusion prepass: the farthest depth the fragment's plane reaches inside its pixel, so every sample it covers holds a bound of its depth.
#include "camera_depth.slang"
[shader("fragment")]
float fsOccluder(float4 position : SV_Position) : SV_Target {
    float z = position.z;
    return camera_occluder_bound(z, 0.5 * (abs(ddx(z)) + abs(ddy(z))), kCameraReversed);
}

// The culled-instances view: an occluded instance drawn through everything in one flat colour.
[shader("fragment")]
float4 fsOccluded(float4 position : SV_Position) : SV_Target {
    return float4(1.0, 0.1, 0.6, 0.5);
}
