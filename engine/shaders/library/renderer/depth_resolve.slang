// source: own, manual 15 "Reference and targets of the post stack"
// Linear depth MSAA resolve (manual 15): nearest, farthest or sample 0 instead of a colour average.
import bindless;
import bindless_ms;
import post_common;

struct DepthResolvePush { uint source; uint samples; uint mode; uint pad; };
ConstantBuffer<DepthResolvePush> gPush;
#if JAGE_SLOT_SEPARATE
// WGSL has no table of multisampled textures: the pass binds the samples by name (manual 07, "Texture slots")
Texture2DMS<float> gDepthSamples;
#endif

[shader("fragment")]
float fsResolveLinearDepth(FullscreenOut i) : SV_Target0 {
#if JAGE_SLOT_SEPARATE
    Texture2DMS<float> depth = gDepthSamples;
#else
    Texture2DMS<float> depth = bindless_texture_ms(gPush.source);
#endif
    uint2 p = uint2(i.position.xy);
    float z = load_ms(depth, p, 0u);
    if (gPush.mode == 2u) return z;
    for (uint s = 1u; s < gPush.samples; ++s) {
        float v = load_ms(depth, p, s);
        z = gPush.mode == 1u ? max(z, v) : min(z, v);
    }
    return z;
}
