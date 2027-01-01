// source: own, manual 15 "Occlusion culling"
// Debug view 13 of occlusion culling (manual 15): the pyramid occlusion.slang tests against.
#include "camera_depth.slang"
ByteAddressBuffer gOccFrame;
ByteAddressBuffer gOccPyramid;

// occlusion.slang's frame words this view reads
static const uint kFFlags = 18u, kFNear = 30u, kFFar = 31u, kFPyramid = 32u, kFlagOrtho = 4u, kFlagReversed = 8u;
uint F(uint i) { return gOccFrame.Load(i * 4u); }
float FF(uint i) { return asfloat(gOccFrame.Load(i * 4u)); }

// the pyramid's farthest occluder depth at one level, near white to far black over the camera's range.
struct ViewPush { uint level; uint pad0; uint pad1; uint pad2; };
ConstantBuffer<ViewPush> gPush;

[shader("fragment")]
float4 fsPyramidView(float4 position : SV_Position) : SV_Target {
    uint levels = gOccFrame.Load((kFPyramid + 64u) * 4u);
    uint level = min(gPush.level, levels - 1u);
    uint4 info = gOccFrame.Load4((kFPyramid + level * 4u) * 4u);
    uint2 size = uint2(info.z & 0xFFFFu, info.z >> 16u);
    uint2 p = min(uint2(position.xy) >> level, size - 1u);
    bool rev = kCameraReversed && (F(kFFlags) & kFlagReversed) != 0u;
    uint at = (level == 0u ? info.x : camera_far_plane(info.xy, rev)) + ((p.y >> 3u) * info.w + (p.x >> 3u)) * 64u + (p.y & 7u) * 8u + (p.x & 7u);
    float z = asfloat(gOccPyramid.Load(at * 4u));
    float n = FF(kFNear), f = FF(kFFar);
    float d = camera_eye_distance(z, n, f, (F(kFFlags) & kFlagOrtho) != 0u, rev);
    float v = camera_is_sky(z, rev) ? 0.0 : saturate(1.0 - log2(max(d, n) / n) / log2(f / n));
    return float4(v, v, v, 1.0);
}
